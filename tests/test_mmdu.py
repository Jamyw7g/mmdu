"""Integration tests for macOS. Pass the path of the binary as the first argument."""

import errno
import os
from pathlib import Path
import resource
import subprocess
import sys
import tempfile
import unittest

MMDU = Path(sys.argv.pop(1)).resolve()


class TestMmdu(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory(prefix="mmdu-probe-")
        cls.addClassCleanup(tmp.cleanup)
        cls.probe = Path(tmp.name) / "probe"
        subprocess.run(["cc", "-std=c11", Path(__file__).with_name("probe.c"),
                        "-o", cls.probe], check=True)

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="mmdu-test-")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def invoke(self, *args, status=0, binary=MMDU, **kwargs):
        result = subprocess.run(
            [binary, *args], cwd=self.root, capture_output=True, text=True, timeout=30, **kwargs
        )
        self.assertEqual(result.returncode, status, result.stderr)
        return result

    def mmdu(self, *args, status=0, **kwargs):
        result = self.invoke(*args, status=status, **kwargs)
        if status == 0:
            self.assertEqual(result.stderr, "")
        else:
            self.assertTrue(result.stderr)
        return result.stdout

    def count_opens(self, *args, fail_at=0):
        result = self.invoke(*args, binary=self.probe,
                             env=dict(os.environ, FAIL_OPEN_NUMBER=str(fail_at)))
        return result.stdout, int(result.stderr)

    def check_du(self, path, *args):
        expected = subprocess.check_output(["/usr/bin/du", "-sk", path], text=True)
        self.assertEqual(self.mmdu("-sk", *args, path), expected)

    def test_default_and_units(self):
        self.assertEqual(self.mmdu(), "0B\t.\n")
        (self.root / "-file").write_bytes(b"f" * 1536)
        self.assertEqual(self.mmdu("-A", "--", "-file"), "1.5K\t-file\n")
        self.assertEqual(self.mmdu("-Ak", "--", "-file"), "2\t-file\n")
        self.assertEqual(self.mmdu("-Ab", "--", "-file"), "1536\t-file\n")
        self.check_du(self.root)

    def test_links_names_and_sparse_files(self):
        sub = self.root / "目录 with spaces"
        sub.mkdir()
        data = sub / ".hidden"
        data.write_bytes(b"data" * 4096)
        os.link(data, self.root / "hard link")
        (sub / "loop").symlink_to("..")
        (sub / "broken").symlink_to("missing")
        (self.root / "symlink").symlink_to(sub)
        os.mkfifo(sub / "pipe")
        with (sub / "sparse").open("wb") as stream:
            stream.truncate(2**30)
        self.check_du(self.root, "-x")
        self.check_du(self.root / "symlink")
        self.check_du(str(self.root / "symlink") + "/")
        stats = {p.lstat().st_ino: p.lstat() for p in [self.root, *self.root.rglob("*")]}
        for flag, size in [("-Ab", sum(s.st_size for s in stats.values())),
                           ("-b", sum(s.st_blocks * 512 for s in stats.values()))]:
            self.assertEqual(self.mmdu(flag, "."), f"{size}\t.\n")

    def test_parallel_hardlinks_and_independent_roots(self):
        for i in range(320):
            sub = self.root / str(i)
            sub.mkdir()
            (sub / "a").write_bytes(b"content")
        for i in range(320):
            os.link(self.root / str(i) / "a", self.root / str(319 - i) / "b")
        for jobs in ("1", "4", "16"):
            self.check_du(self.root, "-j", jobs)
        total = self.mmdu("-b", ".")
        self.assertEqual(self.mmdu("-b", ".", "."), total * 2)

    def test_multiple_batches(self):
        for i in range(2400):
            (self.root / f"{i:04d}-long-file-name").write_bytes(b"x")
        self.check_du(self.root)

    def test_descriptor_budget_and_retry(self):
        for i in range(200):
            sub = self.root / str(i)
            sub.mkdir()
            (sub / "file").write_bytes(b"x")
        baseline = self.mmdu("-b", "-j1")

        def limit_fds():
            resource.setrlimit(resource.RLIMIT_NOFILE, (12, 12))

        with open(os.devnull) as source:
            inherited = [os.dup(source.fileno()) for _ in range(6)]
            try:
                self.assertEqual(self.mmdu("-b", "-j4", pass_fds=inherited,
                                           preexec_fn=limit_fds), baseline)
            finally:
                for fd in inherited:
                    os.close(fd)

        # Failure after startup must not cause completed directories to be rescanned.
        result, opens = self.count_opens("-b", "-j4", fail_at=17)
        self.assertEqual(result, baseline)
        self.assertEqual(opens, 201)

    def test_skip_other_device_before_open(self):
        # The probe supplies a different device number for this entry.
        (self.root / "other-volume").mkdir()
        (self.root / "other-volume" / "file").write_text("contents")
        expected = self.root.stat().st_blocks * 512
        self.assertEqual(self.count_opens("-xb"), (f"{expected}\t.\n", 0))

    def test_apparent_size_overflow(self):
        if os.pathconf(self.root, "PC_MIN_HOLE_SIZE") <= 0:
            self.skipTest("requires sparse file support")
        # Exactly 2**64 logical bytes, plus the directories themselves.
        for i in range(16):
            sub = self.root / str(i)
            sub.mkdir()
            for j in range(64):
                with (sub / str(j)).open("wb") as stream:
                    try:
                        stream.truncate(2**54)
                    except OSError as exc:
                        if exc.errno in (errno.EFBIG, errno.EINVAL):
                            self.skipTest("filesystem limits logical file size")
                        raise
        for jobs in ("1", "4"):
            result = self.invoke("-Ab", "-j", jobs, ".", "0/0", status=1)
            self.assertIn("size overflow", result.stderr)
            self.assertEqual(result.stdout, f"{2**54}\t0/0\n")

    def test_beyond_path_max(self):
        # Use directory descriptors to create a tree deeper than one open() allows.
        fd = os.open(self.root, os.O_RDONLY)
        try:
            for _ in range(100):
                name = "d" * 100
                os.mkdir(name, dir_fd=fd)
                child = os.open(name, os.O_RDONLY, dir_fd=fd)
                os.close(fd)
                fd = child
            with os.fdopen(os.open("leaf", os.O_CREAT | os.O_WRONLY, 0o600, dir_fd=fd), "wb") as f:
                f.write(b"x" * 12345)
            expected = os.stat("leaf", dir_fd=fd).st_blocks * 512
            self.assertEqual(self.mmdu("-b", "."), f"{expected}\t.\n")
            result, opens = self.count_opens("-b", "-j1")
            self.assertEqual(result, f"{expected}\t.\n")
            self.assertLessEqual(opens, 110)

            # The second sibling cannot reuse the first sibling's descriptor.
            # It should take about 11 path segments, not 101 component opens.
            for name in ("left", "right"):
                os.mkdir(name, dir_fd=fd)
                leaf = name + "/file"
                out = os.open(leaf, os.O_CREAT | os.O_WRONLY, 0o600, dir_fd=fd)
                with os.fdopen(out, "wb") as stream:
                    stream.write(b"branch")
                expected += os.stat(leaf, dir_fd=fd).st_blocks * 512
            result, opens = self.count_opens("-b", "-j1")
            self.assertEqual(result, f"{expected}\t.\n")
            self.assertLessEqual(opens, 120)
            self.assertEqual(self.mmdu("-b", "-j4"), result)
        finally:
            os.close(fd)

    @unittest.skipIf(os.geteuid() == 0, "root can read restricted directories")
    def test_parallel_errors_are_complete(self):
        names = [f"dir{i:03d}" for i in range(200)]
        for name in names:
            blocked = self.root / name
            blocked.mkdir(mode=0)
            self.addCleanup(blocked.chmod, 0o700)
        result = self.invoke("-b", "-j4", status=1)
        message = os.strerror(errno.EACCES)
        self.assertCountEqual(result.stderr.splitlines(),
                              [f"{MMDU.name}: ./{name}: {message}" for name in names])

    @unittest.skipIf(os.geteuid() == 0, "root can read restricted directories")
    def test_partial_result(self):
        blocked = self.root / "blocked"
        blocked.mkdir(mode=0)
        self.addCleanup(blocked.chmod, 0o700)
        (self.root / "ok").write_text("ok")
        expected = (self.root / "ok").stat().st_blocks * 512
        self.assertEqual(self.mmdu("-b", ".", status=1), f"{expected}\t.\n")

    def test_options_and_errors(self):
        self.assertIn("Usage:", self.mmdu("--help"))
        for bad in ("0", "-2", "1.5", "65", "x"):
            self.mmdu("-j", bad, status=2)
        self.assertEqual(self.mmdu("missing", ".", status=1), "0B\t.\n")


if __name__ == "__main__":
    unittest.main(verbosity=2)
