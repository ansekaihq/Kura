# kura-tests — module index

## What this module is

Kura is the object store of Ansekai (the game backend platform). An object is a key, some bytes, a content type and metadata. Objects live in buckets (named top-level groups). Kura is built on Tsunagi, the io_uring network and file engine. A Tsunagi `Loop` is one event loop: one thread that runs callbacks.

`kura-tests` is everything that checks Kura and measures it:

- `Kura/tests/`: seven test programs (`checksum_test`, `store_test`, `walk_test`, `record_test`, `crash_test`, `disk_full_test`, `power_test`), a tiny shared test toolkit (`support.hpp`, `support.cpp`), the CMake file, and a fake file system `powercut/powercut_fs.cpp` that can simulate a power cut.
- `Kura/benchmarks/store_bench.cpp`: a speed measurement on a real disk. Nothing runs it automatically.

There is no test framework. The project has its own very small one: `KURA_TEST(name)` registers a function, `KURA_CHECK(cond)` aborts when a condition is false, and `main` in `support.cpp` runs everything. One source file is one executable is one CTest test.

## Where it sits

```
 Ansekai backend (src/storage/*)  --->  Kura library (kura, src/*.cpp)  --->  Tsunagi Loop / files
                                              ^
                       tests + benchmark ------+   (they call the public API in kura/kura.hpp,
                                                    and two private headers: engine.hpp, checksum.hpp, chunk.hpp)
```

- Who calls this module: nobody in production. CTest (`ctest`) runs the tests; a human runs `store_bench` by hand.
- What it calls: the Kura public API (`Store::open`, `put_bytes`, `get`, `list`, `compact`, `snapshot`, ...), the private `kura::detail::crc32c`, `Sha256`, `failing_syncs`, Tsunagi `Loop` and `Timer`, and for the power test the system tools `fusermount3` and `mountpoint`.
- The root `Kura/CMakeLists.txt` adds `tests/` and `store_bench` only when Kura is the top-level project.

## Files

| File | What it holds | Where in the detail |
|---|---|---|
| `Kura/tests/CMakeLists.txt` | `kura_add_test` function, optional FUSE block | [part 1](part-1.md#kuratestscmakeliststxt--builds-every-test-and-the-optional-fuse-test) |
| `Kura/tests/support.hpp` | `KURA_CHECK`, `KURA_TEST`, `TempFolder`, `drive`, `wait<>`, `open_store`, `put`, `read`, `pattern` | [part 1](part-1.md#kuratestssupporthpp--the-tiny-test-toolkit-declarations-and-templates) |
| `Kura/tests/support.cpp` | implementation of the toolkit and the `main` of every test binary | [part 1](part-1.md#kuratestssupportcpp--implementation-and-main-of-every-test-binary) |
| `Kura/tests/checksum_test.cpp` | CRC32C and SHA-256 tests | [part 1](part-1.md#kuratestschecksum_testcpp--tests-for-crc32c-and-sha-256) |
| `Kura/tests/store_test.cpp` | 30 behaviour tests of the store | [part 1](part-1.md#kuratestsstore_testcpp--the-main-behaviour-tests-of-the-store) |
| `Kura/tests/walk_test.cpp` | changes in the middle of a snapshot or a compaction | [part 1](part-1.md#kuratestswalk_testcpp--a-store-that-changes-in-the-middle-of-a-snapshot-or-a-compaction) |
| `Kura/tests/record_test.cpp` | logs with records that no store wrote | [part 1](part-1.md#kuratestsrecord_testcpp--logs-with-records-that-no-store-wrote) |
| `Kura/tests/crash_test.cpp` | `kill -9` survival test | [part 1](part-1.md#kuratestscrash_testcpp--acknowledged-writes-survive-kill--9) |
| `Kura/tests/disk_full_test.cpp` | full disk test with `RLIMIT_FSIZE` | [part 1](part-1.md#kuratestsdisk_full_testcpp--a-full-disk-holds-changes-until-there-is-room) |
| `Kura/tests/power_test.cpp` | power cut and failed fsync tests (needs FUSE) | [part 1](part-1.md#kuratestspower_testcpp--power-cut-and-failed-fsync-tests-needs-fuse) |
| `Kura/tests/powercut/powercut_fs.cpp` | FUSE file system that forgets unsynced data | [part 1](part-1.md#kuratestspowercutpowercut_fscpp--the-fake-file-system-that-forgets-fuse-program) |
| `Kura/benchmarks/store_bench.cpp` | speed measurement | [part 1](part-1.md#kurabenchmarksstore_benchcpp--measures-one-store-on-a-real-disk) |

Also in part 1: [settings and limits](part-1.md#settings-constants-and-limits), [things that bite](part-1.md#things-that-bite), [how to change it](part-1.md#how-to-change-it).

Architecture of the module: [Kura/tests/ARCHITECTURE.md](../../../tests/ARCHITECTURE.md). Turkish: [README](../../tr/kura-tests/README.md).

## Key concepts

- Acknowledged write: a write whose callback said success. Kura promises such a write survives a crash.
- Chunk: the unit with one checksum (CRC32C). Segment: a data file `data/NNNNNNNN.seg`. Log: `log/*.log`, the record of every change. Snapshot: a saved copy of the in-memory index.
- Intent line: the test child writes `I key version` to a pipe before a call, so the parent knows a call may have finished even when the answer line is missing. That key is "unsure": old or new state are both fine.
- `kill -9` (process crash) does not lose the page cache. A power cut does. That is why `power_test` exists.
- FUSE: a user-space file system. `powercut_fs` keeps all in memory and writes to a state folder only what was fsynced, plus a random part of the rest.
- `wait<>` and `drive`: they turn callback code into straight-line code in tests.

## Reading order for a newcomer

1. `README` (this file), then "What this part is" and "How it works" in [part 1](part-1.md).
2. `support.hpp` and `support.cpp`: the toolkit used everywhere.
3. `checksum_test.cpp`: the simplest test.
4. `store_test.cpp`: what Kura promises, one test per rule.
5. `walk_test.cpp` and `record_test.cpp`, `crash_test.cpp`, then `disk_full_test.cpp`.
6. `powercut_fs.cpp` and `power_test.cpp`: the hardest part.
7. `store_bench.cpp`, "Things that bite", then [ARCHITECTURE.md](../../../tests/ARCHITECTURE.md).
