# Architecture of Kura tests and benchmark

Kura is the object store of Ansekai, built on Tsunagi (the io_uring engine; a `Loop` is one event-loop thread). This document explains how its tests are built. Detail per function: [guide/en/kura-tests/part-1.md](../guide/en/kura-tests/part-1.md). Index: [README](../guide/en/kura-tests/README.md). Turkish: [ARCHITECTURE.tr.md](ARCHITECTURE.tr.md).

## The parts and how they talk

```
 CTest
  |-- checksum_test --\
  |-- store_test ------\
  |-- walk_test, record_test
  |-- crash_test -------+--> support.cpp (main, registry, TempFolder, helpers) --> libkura --> Tsunagi Loop
  |-- disk_full_test --/
  '-- power_test (only with fuse3) --> spawns powercut_fs (FUSE daemon) --> state folder
store_bench (separate target, run by hand) --> libkura
```

- Each test file plus `support.cpp` is one executable (CMake function `kura_add_test`). `KURA_TEST` registers functions at static-init time into a function-local static list in `support.cpp`. `main` runs them in order.
- Tests use the public API (`kura/kura.hpp`) plus private headers through the include path `../src`: `checksum.hpp` (`crc32c`, `Sha256`, `to_hex`), `engine.hpp` with the hooks of the tests (`failing_syncs` makes the next fsyncs fail, `room_of_disk` plays the free space, `log_tries` shortens the wait for a full disk, `before_step` runs something in the middle of a walk over the objects), and `chunk.hpp` and `encoding.hpp` to write files by hand.
- `power_test` talks to `powercut_fs` through the file system: it mounts it with `posix_spawn`, polls `mountpoint -q`, and unmounts with `fusermount3 -u`.

## Main data flows

Callback to straight-line code:

```
test -> wait<V>(loop, call) -> call(callback) ; drive(loop, flag)
                                   loop.wait() + 1 ms Timer, until callback sets flag -> returns the answer
```

Crash test (process death):

```
parent --fork--> child: random put/delete/compact/snapshot, writes "I", then "P"/"D" lines to a pipe
parent: sleep, SIGKILL, read pipe (drop half last line), reopen store, compare with expected/unsure
```

Lane tests (`run_lanes` and `LaneBook` in `support.cpp`, used by `crash_test` and `power_test`): 12 calls in the air all the time, puts, deletes and uploads in parts, with snapshots and compactions between them; the parent reads the pipe on a thread, kills, reopens and checks every key.

Walk test (changes in the middle of a snapshot or a compaction):

```
before_step (hook of the engine, the lock is free) -> 60 random changes by Model -> copy the folder
end: the live store, the reopened store and every copy must hold what the Model remembers
```

Power test (power loss):

```
parent mounts powercut_fs(state, seed, point)
child (forked) uses a store inside the mount; parent SIGKILLs it
parent cut_power: fusermount3 -u -> powercut_fs stop() -> cut() rewrites state folder
parent opens the store from the state folder and checks every acknowledged key
```

Inside `powercut_fs`:

```
write/truncate -> node.data + node.pending     (a reader sees it, the disk does not)
fsync(file)    -> pending applied to node.durable   (or EIO and pending dropped on the fail_at-th fsync)
fsyncdir(dir)  -> names of that folder copied live -> durable
cut()          -> only names in durable; each pending write survives 1/2; each 4096 block 3/4
```

## State and where it lives

- Memory: the registry of tests; each `Loop` and store; in `powercut_fs` the maps `live`, `durable`, `handles` and the `Node` data (all global, one `std::mutex`).
- Files: `TempFolder` creates `<base>/kura_XXXXXX` (default `/tmp`) and deletes it in its destructor (not on `abort`). `powercut_fs` has the state folder, rewritten by `cut()`. The store has `data/*.seg`, `log/*.log`, snapshot files.
- Database: none.
- Pipes: the child to parent log lines `I`, `P`, `D`, `F`.
- Process-wide: `disk_full_test` changes `RLIMIT_FSIZE` and ignores `SIGXFSZ`.

## Threads and locks

- A test thread drives its own `Loop`. `many_loops_write_at_once` and `a_loop_that_stops_leaves_no_one_waiting` start several threads, each with its own `Loop`, on one store (the store is thread-safe, with group commit).
- The `drive` timer exists because a post from another loop does not keep a loop awake.
- `powercut_fs`: every operation holds `std::scoped_lock` on one mutex; it also runs with `-s` (single thread).
- `store_bench`: `std::jthread` per loop; `workers.clear()` joins.

## How it fails and recovers

- A failed `KURA_CHECK` calls `std::abort()`: the binary stops, later tests do not run, the temp folder stays.
- A hang is a bug: set `KURA_WATCHDOG=n` (`alarm`) while debugging; CTest kills at 300 s.
- `power_test` retries `fusermount3 -u` up to 200 times, and waits up to about 4 s for the mount.
- The tests check Kura's recovery rules: torn log end skipped, whole records behind a broken one counted and kept, records missing between two logs counted, log repairs lost segments, a flipped byte gives `Error::Corrupt`, a full disk holds a change and retries, a failed fsync gives `Error::Io` and no snapshot.

## Security boundaries

There is no network or user input here. The tests trust the machine: they need `/tmp` write, `/dev/fuse`, `fusermount3` and `mountpoint` for `power_test`. `powercut_fs` runs as the normal user, no root. It removes and recreates its state folder in `cut()`; point it only at a throwaway folder. The benchmark expects an empty folder and exits on any error.

## Performance limits

- `store_test` and others use small chunk and segment sizes (`small()`: 64 KiB and 1 MiB; crash tests 32 KiB and 512 KiB) so borders are crossed often.
- `/tmp` may be memory, where fsync is free; `a_loop_that_stops_leaves_no_one_waiting` uses `TempFolder(".")`.
- `readdir` in `powercut_fs` scans the whole map; fine for tests.
- `store_bench`: 20000 small (4096 B) writes per thread with 64 in flight; 32 large (8 MiB) writes with 4 in flight; read piece 1 MiB; default 4 threads; `BENCH_NOSYNC` disables fsync.

## How it is tested

This module is the test suite. Files: `checksum_test.cpp` (CRC32C, SHA-256), `store_test.cpp` (rules, streaming, ranges, uploads, restart, replica changes, corruption, compaction, threads, fsync failure, odd file names), `walk_test.cpp` (changes during a snapshot and a compaction), `record_test.cpp` (records that no store wrote, a log that is broken in the middle), `crash_test.cpp` (`kill -9`), `disk_full_test.cpp` (`RLIMIT_FSIZE` and the reserve), `power_test.cpp` (power cut, failed fsync). It is not tested by itself. Without `fuse3` the `power_test` is silently not built, so a machine can skip the most important durability test.

## How to add or change

1. New test in an existing binary: add `KURA_TEST(name) { ... }`, use `wait<>` and `KURA_CHECK`. No CMake change.
2. New binary: new `.cpp` with `support.hpp`, add `kura_add_test(name file.cpp)`. Do not write `main`.
3. New fault in the fake disk: add state and an env variable in `powercut_fs.cpp` (like `fail_at`), apply it in the FUSE function, set it in `power_test.cpp` before `mount`, unset after.
4. New random action: add it to `Lane` in `support.cpp` (both lane tests get it) and to `Model` in `walk_test.cpp`. For the tests with one call at a time edit `child` in both `crash_test.cpp` and `power_test.cpp` (copies, keep equal). Write an `I` line before and a result line after, teach the parser.
5. New benchmark phase: a lambda for `on_threads` in `store_bench.cpp`, reuse `put_many` and `read_many`.

Keep in mind: `next_version` must only grow; the tests `a_segment_number_is_never_given_twice` and `small_objects_survive_a_lost_segment` encode engine rules, so changing those rules breaks them on purpose; moving `engine.hpp` or `checksum.hpp` breaks the tests.
