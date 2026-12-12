"""Time mmdu and du on the same tree, checking every result before reporting."""

from pathlib import Path
from statistics import median
from subprocess import check_output
import sys
from tempfile import TemporaryDirectory
from time import perf_counter


def generate(directory, levels):
    for i in range(100):
        (directory / str(i)).write_bytes(b"mmdu sample\n")
    if levels > 1:
        for name in ("left", "right"):
            child = directory / name
            child.mkdir()
            generate(child, levels - 1)


def benchmark(directory):
    commands = [
        ["/usr/bin/du", "-sk"],
        ["./mmdu", "-sk", "-j", "1"],
        ["./mmdu", "-sk"],
    ]
    samples = [[] for cmd in commands]
    expected = None
    for run in range(7):
        for cmd, times in zip(commands, samples):
            start = perf_counter()
            output = check_output([*cmd, directory])
            elapsed = (perf_counter() - start) * 1000
            if expected is None:
                expected = output
            if output != expected:
                raise SystemExit(f"{cmd} returned {output!r}, expected {expected!r}")
            if run >= 2:
                times.append(elapsed)
    print(f"{int(expected.split()[0])} KiB, median of 5 runs after 2 warmups")
    for cmd, times in zip(commands, samples):
        print(f"{' '.join(cmd):24} {median(times):8.2f} ms")


if __name__ == "__main__":
    if len(sys.argv) == 2:
        benchmark(Path(sys.argv[1]).absolute())
    elif len(sys.argv) == 1:
        with TemporaryDirectory(prefix="mmdu-bench-") as tmp:
            print("Creating 1,023 directories and 102,300 small files...", flush=True)
            generate(Path(tmp), 10)
            benchmark(tmp)
    else:
        raise SystemExit("Usage: python3 tests/benchmark.py [directory]")
