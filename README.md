# mmdu

`mmdu` is a fast disk usage tool for macOS, written in C. Like `du -sh`, it prints one human-readable total per path. It reads file metadata in batches, an approach inspired by [dumac](https://github.com/healeycodes/dumac).

## Build and run

You need macOS and the Xcode Command Line Tools. The executable uses only system libraries.

```sh
make
./mmdu                        # Summarize the current directory
./mmdu ~/Downloads ~/Desktop  # Print separate totals in the order given
./mmdu -j 8 /path/to/dir      # Use up to 8 concurrent workers
./mmdu -sk .                  # Print KiB for comparison with du -sk
./mmdu -b .                   # Show allocated space in bytes
./mmdu -Ab .                  # Show apparent size in bytes
./mmdu -x .                   # Stay on the starting filesystem
./mmdu --help
```

| Option | Effect |
| --- | --- |
| `-s` | Summarize each path independently (default). |
| `-h` | Display human-readable sizes in powers of 1024 (default). |
| `-k` | Round the total up to the nearest KiB. |
| `-b` | Print the total in bytes. |
| `-A` | Measure apparent size. Combine with `-h`, `-k`, or `-b` to choose the output unit. |
| `-x` | Skip directories on other filesystems. |
| `-j N` | Set the worker limit to an integer from 1 to 64. The default is the number of online CPUs, capped at 4. |
| `--help` | Print usage information and exit. |

## How mmdu counts disk usage

- **Allocated space.** By default, `mmdu` counts the space the filesystem reports as allocated, including space used by directories themselves. A sparse file can occupy much less space than its apparent size (`-A`). APFS clones can share blocks, so deleting a directory may free less space than the reported total.
- **Hard links.** Within each input path, `mmdu` counts a file once per device and inode pair. If two input paths contain the same file, both totals include it.
- **Symbolic links.** During traversal, `mmdu` counts the link itself. To scan the target of a directory symlink passed on the command line, add a trailing slash, as in `./mmdu /tmp/`.
- **Mount points.** With `-x`, `mmdu` checks each subdirectory's device number from its parent before opening it. It skips directories on other filesystems and checks the device number again after opening a directory.

## Errors and exit status

| Exit code | Meaning |
| ---: | --- |
| 0 | All paths were processed successfully. |
| 1 | An error occurred while processing one or more paths. |
| 2 | The command-line arguments were invalid. |

If a subdirectory is unreadable, `mmdu` reports its path on standard error and prints a partial total for the accessible entries. If a total exceeds the maximum unsigned 64-bit value, `mmdu` reports `size overflow`, omits that total, and continues with the remaining paths.

## How it works

`getattrlistbulk` reads up to 128 KiB of directory entry metadata per call. Each worker adds file sizes to a local total. Only directories and files with multiple hard links require a lookup in the shared deduplication table. On filesystems that lack bulk enumeration, `mmdu` falls back to `readdir` and `fstatat`.

Grand Central Dispatch starts workers on demand. Workers share a stack of directories to scan. After opening the root directory, `mmdu` limits concurrency based on available file descriptors, accounting for descriptors inherited from the parent process.

If a worker encounters `EMFILE` (too many open files) before it can start reading a directory, the other workers finish their current scans and release their descriptors. One worker then processes the remaining directories, including the one that failed. If it still cannot open a directory, it reports the error.

For deep directory trees, each worker caches at most one parent directory descriptor. When possible, it opens the next directory relative to that descriptor. Otherwise, it opens the path from the root in segments shorter than `PATH_MAX`, splitting only at directory boundaries.

## Tests and benchmarks

The test and benchmark scripts require Python 3 and use only the standard library.

```sh
make test
make bench
python3 tests/benchmark.py /usr/share
```

`make bench` creates 1,023 temporary directories and 102,300 small files, then removes them after the benchmark. The file data takes about 400 MiB on APFS with 4 KiB allocation blocks.

To benchmark an existing directory, pass its path to `tests/benchmark.py` as shown above. Choose a directory whose contents will stay stable during the test. The script checks that all three commands produce identical output on every run. It reports the median of five timed runs after two warmups.

These sample results were measured on an Apple silicon Mac with APFS and a warm cache. Timings vary with storage, directory structure, and system load.

| Directory | `du -sk` | `mmdu -sk -j 1` | `mmdu -sk` |
| --- | ---: | ---: | ---: |
| Generated tree of small files | 326.90 ms | 106.46 ms | 48.14 ms |
| `/usr/share` | 110.01 ms | 36.19 ms | 20.66 ms |
