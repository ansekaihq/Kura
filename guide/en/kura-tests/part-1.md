# kura-tests — part 1: tests, power-cut file system and benchmark

## What this part is

Kura is the object store of Ansekai (Ansekai is the game backend platform). It keeps objects (a key, some bytes, a content type and metadata) inside buckets (named groups of objects, like folders at the top level). It is built on Tsunagi, the io_uring network and file engine. A Tsunagi `Loop` is one event loop: one thread that turns and runs callbacks. Every Kura call that touches the disk answers through a callback on a loop.

This part is everything that checks Kura and measures it:

- `Kura/tests/`: seven test programs (`checksum_test`, `store_test`, `walk_test`, `record_test`, `crash_test`, `disk_full_test`, `power_test`) plus a tiny shared test toolkit (`support.hpp` / `support.cpp`), the CMake file that builds them, and a fake file system (`powercut/powercut_fs.cpp`) that can simulate a power cut.
- `Kura/benchmarks/store_bench.cpp`: a program that measures how fast one store is on a real disk. Nothing runs it by itself.

There is no test framework (no GoogleTest). The project writes its own very small one: a macro `KURA_TEST(name)` registers a function, a macro `KURA_CHECK(cond)` aborts the process when a condition is false, and `main` in `support.cpp` runs all registered tests in order. One source file is one executable is one CTest test.

## How it works from start to finish

Building: the root `Kura/CMakeLists.txt` adds `tests/` and the `store_bench` target only when Kura is the top-level project (`PROJECT_IS_TOP_LEVEL`). `tests/CMakeLists.txt` calls the function `kura_add_test(name source)` for each test. The `power_test` and the `powercut_fs` helper are built only when `fuse3` is found through pkg-config.

Running one test binary:

```
main()  (support.cpp)
  |-- optional: KURA_WATCHDOG=n  ->  alarm(n)  (kills a hang with SIGALRM)
  |-- for each registered test (registered at static-init time by KURA_TEST)
  |       print its name to stderr, call it
  |-- print "N tests passed", return 0
```

A typical test (`store_test.cpp`):

```
TempFolder (mkdtemp in /tmp)  ->  Loop  ->  open_store()  ->  calls wrapped with wait<>()
   wait<>() starts a callback call, then drive() turns the loop until the callback sets a flag
```

The three "hard" tests prove that acknowledged writes survive harsh deaths:

```
crash_test:   parent forks child -> child writes randomly, logs intent/answer lines to a pipe
              parent sleeps, SIGKILLs child, reads the pipe, reopens the store, checks every key

power_test:   parent starts powercut_fs (FUSE) on a mount point
              child (forked) uses a store inside the mount, logs to a pipe
              parent SIGKILLs the child, then unmounts the fake disk = power cut
              the fake disk writes to a state folder only what was fsynced (plus random parts)
              parent reopens the store from the state folder and checks every key
```

The pipe log has three line kinds: `I key version` (intent: the call is about to start), `P key version` (a put was answered), `D key 0` (a delete was answered). In `power_test` the flood child also writes `F key version` (a put that failed). The intent line is written first because the store may finish the write and die before the answer line is sent. So the last intent without an answer is "unsure": that key may hold the old state or the new one, both are allowed.

## Files

### `Kura/tests/CMakeLists.txt` — builds every test and the optional FUSE test

A short build file. It finds `Threads`, defines one helper function, and registers the tests.

#### `kura_add_test(name source)` (CMake function)
Makes one executable from `source` plus `support.cpp`, links it with `kura` and `Threads::Threads`, adds include directories for the tests folder and for `../src` (so tests can include private headers such as `checksum.hpp` and `engine.hpp`), turns on `-Wall -Wextra`, and registers it with `add_test`. Each test has a `TIMEOUT` of 300 seconds. Called for `checksum_test`, `store_test`, `walk_test`, `record_test`, `crash_test`, `disk_full_test`, and (only with FUSE) `power_test`.

#### FUSE block
`find_package(PkgConfig)` then `pkg_check_modules(FUSE3 ...)`. If `fuse3` exists, it builds the `powercut_fs` executable (C++23, links `PkgConfig::FUSE3`), then builds `power_test`, passes it the compile definition `KURA_POWERCUT_FS` (the full path of the `powercut_fs` binary, via a generator expression), and makes `power_test` depend on `powercut_fs`. Without fuse3 the power test is silently not built. Why FUSE: it gives a file system that can forget unsynced data without needing root.

### `Kura/tests/support.hpp` — the tiny test toolkit (declarations and templates)

Included by every test. It pulls in `kura/kura.hpp`, the Tsunagi `Loop` and `Timer`.

#### `KURA_CHECK(condition)` (macro)
If the condition is false, prints `file:line: check failed: <text>` to stderr and calls `std::abort()`. It is a macro (not `assert`) so it also works in release builds. Side effect: the whole test binary dies at the first failed check, so one failure stops all later tests in that binary. Note that the checks run inside callbacks and timers too (for example in `disk_full_test`).

#### `KURA_TEST(name)` (macro)
Declares a static function `name`, a static `Registration` object named `name_registration` (its constructor adds the function to the list), and starts the function body. So you write `KURA_TEST(my_test) { ... }`. Tests run in the order of their definition in the file (static init order inside one translation unit is source order).

#### `namespace kura::test`
- `TestFunction`: `void (*)()`, a test is a function without arguments.
- `class Registration`: constructor `Registration(const char *name, TestFunction function)` only adds to the list kept in `support.cpp`.
- `class TempFolder`: a folder removed at the end of the test (RAII). Constructor takes a base path, default `"/tmp"`. Comment explains why: `/tmp` is often memory, where fsync costs nothing, so tests that need a real disk pass another base. `path()` returns the folder path. Not copy-safe: copying it would delete the folder twice (unclear: no copy rules are declared; nobody copies it in this part).
- `drive(loop, done)`: turns the loop until the bool flag is true. Another loop (another thread) can be the one that sets the flag.
- `wait<Value>(loop, call)` (template): runs `call`, giving it a callback that stores the answer in an `optional<expected<Value, Error>>` and sets a flag; then `drive`s the loop until the flag is set; returns the answer. `Value` can be `void` too (then the callback type is `DoneCallback`, as the tests write). It is how callback code becomes straight-line code in tests. If the callback is never called, `wait` never returns (that is what `KURA_WATCHDOG` is for).
- `open_store(loop, options)`: opens a store, returns the `shared_ptr<Store>`, aborts the test if opening fails.
- `put(loop, store, bucket, key, bytes, options)`: writes a whole object and waits; aborts on failure; returns `ObjectInfo`.
- `put_part(loop, store, upload, number, bytes)`: writes a whole part and waits; returns its info or the first error.
- `read(loop, store, bucket, key, range, piece)`: reads an object (or a `Range` of it) in pieces of `piece` bytes (default 4096) and returns the whole bytes, or the `Error` of the first failing step (`get` or a `read`).
- `pattern(size, seed)`: deterministic pseudo-random bytes, different per seed.
- `run_lanes(options, out, first_version, seed)`: the process that gets killed in the lane tests, see below.
- `class LaneBook`: what the parent knows about the lanes over all the kills. `read(in)` takes in the lines of a pipe, `check(loop, store)` compares a store with them.

### `Kura/tests/support.cpp` — implementation and `main` of every test binary

#### anonymous `tests()`
Returns a function-local static `vector<pair<const char*, TestFunction>>`. A function-local static is used so the list exists when static `Registration` objects are built (avoids the static init order problem).

#### `Registration::Registration`
Appends the name and function to `tests()`.

#### `TempFolder::TempFolder(base)`
Builds the pattern `<base>/kura_XXXXXX`, calls `mkdtemp`, checks it worked, stores the path.

#### `TempFolder::~TempFolder`
`std::filesystem::remove_all(path_)`. Removes everything, including the store inside.

#### `TempFolder::path`
Returns the stored path.

#### `drive`
Makes a `Timer` that fires every 1 ms with an empty callback, then loops `loop.wait()` until `done`. Why the timer: a post (a message sent to a loop from another loop/thread) does not keep a loop awake by itself; without a pending timer `loop.wait()` could sleep forever. The same trick is copied in `store_bench.cpp`. Edge case: `done` is read through a `const bool &`, so another thread sets it; it is not atomic (unclear: it relies on loop wake-ups for visibility; tests only set it from the same loop in practice).

#### `open_store`
Calls `Store::open(loop, options, callback)` through `wait`, `KURA_CHECK`s the result.

#### `put`
Calls `store.put_bytes(...)` through `wait`, checks, returns the info.

#### `read`
Opens a reader with `store.get`. If that fails returns `unexpected(error)`. Then repeats: `reader->read(buffer, callback)` through `wait`, until a read returns 0 bytes, appending each piece. Returns the bytes.

#### `pattern`
xorshift64 generator: the state starts as `seed * 0x9e3779b97f4a7c15 + 1`, then for each byte it does `state ^= state << 13; ^= >> 7; ^= << 17` and takes the low byte. Same seed and size always give the same bytes, so a test can rebuild the expected bytes without storing them.

#### `put_part`
`store.put_part`, `write` and `finish` through `wait`.

#### `run_lanes` and the class `Lane`
12 lanes on one loop, each with 6 keys of its own. A lane makes one call after the other: a put (small or up to 150 KB), a delete, or an upload in two parts whose first part is sent twice. So 12 calls are in the air all the time. A snapshot starts as soon as the last one ended, and a compaction every 5 ms. Every lane writes `I key version` before a call and `P` (answered) or `N` (refused) after it.

#### `LaneBook::read`, `LaneBook::check`
`read` keeps the last answered version of every key and the calls without an answer. `check` wants each key to hold its version, or what the call without an answer would leave, and nothing else in the bucket.

#### `main`
If env `KURA_WATCHDOG` is set, calls `alarm(seconds)`: when the alarm fires the process dies with SIGALRM, so a hang stops there and a debugger shows where it waits. Then runs each test, printing its name to stderr, and finally prints `<n> tests passed`. Returns 0. (Failures never reach the return: they abort.)

### `Kura/tests/checksum_test.cpp` — tests for CRC32C and SHA-256

Includes the private `checksum.hpp` (the include path to `../src` makes this work). Uses `kura::detail::crc32c`, `Sha256` and `to_hex`. CRC32C is the checksum of every chunk; SHA-256 is the object etag.

#### anonymous `sha(bytes, piece)`
Hashes `bytes` in pieces of `piece` bytes (default `SIZE_MAX` = all at once) with `Sha256::update`, then `finish()`, and returns lowercase hex using `to_hex`.

#### `KURA_TEST(crc32c_matches_the_standard)`
- `crc32c("123456789") == 0xe3069283` (the standard check value), and `crc32c("") == 0`.
- Chaining: `crc32c(second_part, crc32c(first_part))` equals `crc32c(whole)` for a 10007-byte pattern split at 500. So the second argument of `crc32c` is the running value.
- Flipping one bit (byte 777) changes the checksum.

#### `KURA_TEST(checksums_of_two_pieces_join)`
`crc32c_join` gives the checksum of the whole for every split, `CrcJoiner` the same for 200 pieces of one size.

#### `KURA_TEST(a_sealed_chunk_has_the_checksum_of_its_bytes)`
`seal_chunk` for lengths around the limits: the checksum is that of the bytes, the size is `chunk_space`, `decode_blocks` gives the checksum of every block, and nothing for another chunk, zeros or half of them.

#### `KURA_TEST(sha256_matches_the_standard)`
Checks the known digests for `""`, `"abc"`, the 56-byte NIST string, and one million `'a'`. Then hashes a 100003-byte pattern with pieces 1, 63, 64, 65 and 4096 (around the 64-byte block border) and checks all equal the one-shot digest.

### `Kura/tests/store_test.cpp` — the main behaviour tests of the store

Also includes the private `engine.hpp` (for `kura::detail::failing_syncs`). Many `using` lines bring names in. Every test uses `TempFolder`, a `Loop` built from `kLoop`, and `small(path)` options.

#### constants and helpers (anonymous namespace)
- `kLoop`: `LoopOptions{.entries = 256, .buffer_count = 16, .buffer_size = 2048}`. Loop settings for tests (io_uring queue size and registered buffers; exact meaning is in Tsunagi, not here).
- `small(path)`: `Options` with `chunk_size` 64 KiB and `segment_size` 1 MiB. Small values so a few objects cross chunk and segment borders. (Chunk = the unit with one checksum; segment = a data file `data/NNNNNNNN.seg`.)
- `make_bucket(loop, store, name)`: creates a bucket, checks it worked.
- `error_of(result)`: checks that a `expected<void, Error>` is an error and returns it, so tests can compare codes.

#### `buckets_have_rules`
Bad names `ab`, `Upper`, `-start`, `end.`, `with space`, `a_b` give `Error::InvalidName`. Creating `saves` works; again gives `BucketExists`; `buckets()` lists it. Dropping a non-empty bucket gives `BucketNotEmpty`; dropping a missing one `BucketNotFound`. `put` into a missing bucket gives `BucketNotFound`; an empty key or a 1025-byte key gives `InvalidName` (so a key is 1 to 1024 bytes).

#### `objects_come_back_whole`
Puts `hello` with content type and metadata. Checks size 5, the etag equals the SHA-256 of `hello`, `sequence == 2` (the bucket creation was sequence 1) and `created_ms > 0`. Reads it back, checks `head` (content type, metadata, etag). Missing key gives `NotFound` for both `head` and `read`. An empty object works (size 0, reads as empty).

#### `a_big_object_streams_in_and_out`
Streams a 3 MiB + 12345 byte object through the writer (`store->put`) with growing odd piece sizes (`step = step*3 + 17`) so writes cross chunk borders in all ways, then `finish`. Reads it back in 7777-byte pieces. Then reads ranges (`Range{start, length}`) at starts 0, 1, 65535, 65536, 65537, 1048576, size-1 and lengths 0, 1, 100, 65536, 200000 and compares with `substr`. A range starting at the size (length 1) or past the size gives `InvalidRange`. Finally `stats().segments >= 3`.

#### `writers_say_no_to_misuse`
With `max_object_size = 100`: writing 101 bytes gives `TooLarge`; the writer can still `finish` (once); a second `finish` gives `Finished`; a `write` after finishing gives `Finished`. Also shows `b-1` is a valid bucket name (digits and dash).

#### `overwrite_delete_and_list`
Puts six keys, overwrites one. `list("saves", "players/1/")` returns the three keys in byte order with no `next`. Paging: `list(prefix, after, limit)`: first page of 2 has `next == "players/1/b"` (next page starts after the last key of the page). Second page returns 3 keys, no `next`. `list("nothing")` gives `BucketNotFound`. Removing a key works, removing it again gives `NotFound`, and the list then has 5 objects.

#### `a_reader_keeps_its_version`
Opens a reader on a 200000-byte object, then overwrites the key and deletes it. The reader still reads the old full bytes. So a reader is bound to the version it opened (the old bytes stay on disk while readers hold them).

#### `uploads_join_parts_without_copies`
Multipart upload. `begin_upload` returns an id string of 32 characters. Parts 3, 1 (wrong bytes, 5 long), 2, then 1 again with the right bytes: a part sent again replaces the old one. Part number 0 gives `InvalidPart`; an unknown upload id gives `UploadNotFound`. The object is not visible until completion. `complete_upload` with parts `{1,4}` (4 missing) or `{1,1}` (repeat) gives `InvalidPart`. With `{1,2,3}` it works: size is the sum, the etag ends with `-3`, the content type from `begin_upload` is kept, and `stats().disk_bytes` did not change (no bytes copied). Reads of the whole and a range across the part border match. Completing again gives `UploadNotFound`. A second upload with a part is aborted by `abort_upload`, and `stats().uploads == 0`.

#### `everything_survives_a_restart`
Writes buckets, objects, overwrites, drops one bucket, and leaves a pending upload with one part. Then reopens three times. Checks buckets, bytes, metadata, and `stats().sequence`: equal to the saved one in rounds 0 and 1, +1 in round 2 (the completion that happened in round 1). In round 1 it takes a `snapshot` and completes the upload; in round 2 the upload object `u` reads as `part`. At the end at most 3 `.log` files remain in `log/`, so snapshots and restarts clean old logs.

#### `changes_tell_a_replica_what_happened`
With `kept_changes = 4`: after create bucket, two puts and a delete, `changes(0)` returns 4 changes in order (`CreateBucket`, key `a`, ..., last `Delete` with sequence 4). `changes(2)` returns 2; `changes(2, 1)` (limit 1) returns 1. After a fifth write the oldest fell out, so `changes(0)` gives `TooOld` (the replica must copy everything), `changes(1)` still returns 4. A replica is another copy of the store that follows this one.

#### `a_flipped_byte_is_found`
Writes a 100000-byte object, closes the store, flips one bit (`0x20`) at offset 50000 of `data/00000001.seg` with `pread`/`pwrite`, reopens, and the read gives `Error::Corrupt` (the chunk checksum catches it).

#### `a_torn_log_end_is_skipped`
Appends 44 bytes of garbage (a 4-byte length `0x30` and text) to every file in `log/`, imitating a crash in the middle of a record. Then twice: reopen, old data readable, write a new object. In the end both new objects exist. So the garbage tail is skipped and later records are written after a clean point.

#### `compaction_gives_space_back`
Writes 60 objects of 50000 bytes. Opens a reader on `k3`. Deletes every key except those with `index % 5 == 3`. `compact(loop, 0.5, done)` (the number is the share of dead space at which a segment is rewritten; the exact rule lives in the engine) returns a `CompactResult` with `segments >= 2` and `freed_bytes > 0`, and `disk_bytes` shrinks. The reader opened before still reads `k3` whole. After a restart the 12 kept objects are still right and the list has 12 entries.

#### `a_dropped_writer_stays_silent`
Starts a writer, calls `write` with 300000 bytes, and destroys the writer before the answer. The write callback must never be called (`called` stays false). The half object does not exist, and the store still works for others. So dropping a writer is safe and cancels it quietly.

#### `many_loops_write_at_once`
Six threads, each with its own `Loop`, each writes 40 objects (sizes `index*997 % 90000`) into one shared store. Checks 240 writes, then closes and reopens the store and checks every object, and `stats().objects == 240`, `stats().sequence == 241`. Shows the store is thread-safe and that writes share one log and one fsync (group commit).

#### `a_loop_that_stops_leaves_no_one_waiting`
Uses `TempFolder(".")` (a real disk, so fsync takes time). Defines a local `burst(prefix, count)`: runs a loop with 32 puts always in flight, until `count` are answered, then returns (the loop stops turning). 20 rounds, each with two threads: `quick` (100 writes) and `long_one` (340 writes) on the same store. The quick loop stops while the other still has writes in the air; the shared fsync group must not wait for the stopped loop. At the end `objects == 20 * 440`. If a stopped loop left someone waiting, the test would hang (the 300 s CTest timeout).

#### `small_objects_survive_a_lost_segment`
Writes small objects (1000 and 30000 bytes, and an empty one) that ride in the log, so their answer did not wait for the segment file. Closes, then truncates every file in `data/` to size 0 (a power cut can lose the page-cache bytes of segments). Opens twice, and every object reads right (including the last version of `b`, 30000 bytes, and `empty`). So the log can repair the segments.

#### `a_segment_number_is_never_given_twice`
Writes and deletes an object; restart and compact (`result->segments == 1`: after a start nothing writes into the last segment, compaction takes it whole); restart and write a 200000-byte object (goes straight to a segment); restart and read it: must be the new bytes. The point: if a new segment reused an old number, the log's old repair bytes would overwrite it. The log still carries bytes for the old segment.

#### `an_upload_without_its_part_still_opens`
Makes an upload with one part, closes. Next start completes the upload (it is written in a new log). Then the test cuts the last 8 bytes off the first log (a bad sector). Reopening must not fail: `kept` still reads, and `pack.zip` is `NotFound` (the second log names a part the replay never saw, so the completion is dropped).

#### `nothing_is_kept_after_a_failed_fsync`
Opens with `.sync = true`. Sets `kura::detail::failing_syncs = 1` (a test hook: the next fsync in the engine fails once, as Linux can). A writer's `write` works, `finish` gives `Error::Io`. A following `snapshot` also gives `Error::Io`, and no `snapshot` file exists (writing a snapshot of memory would keep data that never reached the disk). The counter ends at 0. This hook is read in `engine.cpp`.

#### `strange_names_in_the_folders_are_left_alone`
Puts decoy files in `data/` and `log/`: `zzzzzzzz.seg`, `0000000g.seg`, `.DS_Store`, `zzzzzzzzzzzzzzzz.log`, and a folder named `00000009.seg`. The store must open, read old data, write a 200000-byte object, and leave the decoy untouched. So file names are parsed strictly (hex digits only), and anything else is ignored.

#### `a_small_range_reads_only_its_blocks`
Chunks of 256 KiB. Ranges of every kind over blocks and chunks give the right bytes. Then a byte in one block is flipped on the disk: ranges in other blocks still read, a range in this one and the whole object are `Corrupt`. With broken block checksums the range falls back to the whole chunk.

#### `chunks_without_block_checksums_are_read_and_get_them_by_compaction`
Zeroes what lies behind a chunk, like a store of an older version. Ranges still read, and after a compaction the copy has block checksums: a broken byte in another block doesn't matter anymore.

#### `a_writer_takes_the_memory_it_needs`
200 writers with one byte each stay below 4 MiB of heap together (`mallinfo2`). An object written in steps that grow from 1 byte reads back whole.

#### `a_part_that_is_replaced_while_it_is_joined_refuses_the_object`
40 uploads of 400 parts. Another thread sends parts again, in other sizes, while `complete_upload` runs. It succeeds with the parts it saw or gives `InvalidPart`, and every object reads whole, also after a restart.

#### `uploads_have_limits`
Part numbers, `max_object_size` for the parts together, `find_upload` and `uploads`, `max_uploads` (`TooMany`), and `upload_lifetime` in both places that forget old uploads.

#### `buckets_have_limits_and_take_their_uploads_along`
`max_buckets`. A bucket with objects keeps its uploads. A dropped one takes them along, and a new bucket of the same name gets nothing of the old one.

#### `pages_have_an_end`
A limit of 0 gives an empty page without `next`. 10050 objects come in two pages, and so do their changes.

#### `long_names_keep_fewer_changes`
40 MB of names in the changes: the oldest are dropped before `kept_changes` is reached.

#### `a_chunk_from_a_store_with_bigger_segments_still_moves`
A store opened with smaller segments than its chunks need still compacts.

#### `the_store_follows_no_symlink`
A `snapshot.tmp` that points to a file of somebody else is replaced and that file stays as it was. Symlinks with names of segments and logs are ignored, and a `snapshot` that is a symlink stops the open.

### `Kura/tests/walk_test.cpp` — a store that changes in the middle of a snapshot or a compaction

Uses the hook `before_step` of the engine: a function that runs before every step of a walk over the objects, while the lock is free. So the changes come at exactly the moments that matter, not by luck.

#### `BetweenSteps`, `Model`
`BetweenSteps` sets the hook for a scope. `Model` changes a store at random (puts, deletes, uploads, dropped buckets that come again, compactions) and remembers what it must hold; `check` compares everything, `leave_garbage` gives a compaction work.

#### `a_snapshot_misses_no_change_that_comes_meanwhile`
12 seeds. 60 changes before every step of a snapshot, and a copy of the folder each time, which is what a killed process leaves. The live store, the store after a restart and every copy must hold what the model says, and `changes` must give the same history after the restart.

#### `compaction_moves_nothing_that_changed_meanwhile`
The same during a compaction.

#### `other_threads_read_and_write_between_two_steps`
Every step waits for another thread that puts and reads. A walk that kept the lock would never end.

#### `a_dropped_store_leaves_its_folder_alone`
60 rounds: a store with a snapshot every few writes goes away in the middle of one, and the next one opens the folder at once.

#### `writers_can_finish_after_their_store`
A writer that is still open finishes after the last `shared_ptr<Store>` went.

#### `short_runs_get_a_snapshot_too`
40 starts that each write too little for a snapshot get one together.

### `Kura/tests/record_test.cpp` — logs with records that no store wrote

Writes records by hand (`record`, `put_payload`) with a checksum that fits.

#### `an_object_that_does_not_fit_its_chunks_is_corrupt`
A size that is not the sum of the chunks, a chunk behind the end of its segment or in no segment, a wrong checksum: the store opens with everything else, only this object gives `Corrupt`, and it can be deleted.

#### `a_record_that_no_store_wrote_stops_the_open`
Records that end too early, chunks that begin before their segment or overflow, an unknown kind: the open gives `Corrupt`.

#### `changed_records_never_break_the_process`
400 times one record of a real log gets other bytes. The store opens and can be read, compacted and snapshotted, or it says `Corrupt`. Run it with the sanitizers.

#### `records_behind_a_broken_one_are_counted_and_kept`
Six objects, then the log is damaged. Half a record and zeros at the end: nothing is unread and the store compacts. One flipped byte in the third object: the two before it are there, three records are unread and `compact` gives `Corrupt`. The store takes a new object; after a snapshot the log is there as `.log.broken`. The next open has the three objects, nothing unread, and compacts again.

#### `a_record_missing_between_two_logs_is_counted`
Three logs with records and an empty one behind the first, and the last record of the first one is broken: nothing whole comes behind it in its file. The open has six of the seven objects, one record is unread and `compact` gives `Corrupt`. After a snapshot the next open has nothing unread, and the first log is there as `.log.broken`.

### `Kura/tests/crash_test.cpp` — acknowledged writes survive `kill -9`

Two tests. They use real processes: `fork`, a pipe, `SIGKILL`.

#### anonymous `options(path)`
Options: `chunk_size` 32 KiB, `segment_size` 512 KiB, `snapshot_after` 64 KiB. Small numbers so compaction and snapshots happen often. (`snapshot_after` is the size at which the store writes a snapshot by itself; exact rule is in the engine.) The same function exists in `power_test.cpp`.

#### `size_of(version)`
`version * 7919 % 150000`: the object size for a version, so the expected bytes are `pattern(size_of(v), v)` and the parent can rebuild them from just the version number.

#### `child(path, out, first_version, seed)` (`[[noreturn]]`)
The process that gets killed. Opens a store on its own loop, creates the bucket `crash` if there is none, then forever picks a random action out of 20:
- 0-14 (75 percent): put to key `k0..k39`. Writes `I key version` first (with `dprintf` to the pipe), puts `pattern(size_of(version), version)`, writes `P key version` if it succeeded, `version++`.
- 15-17: delete. Writes `I key 0`, removes, writes `D key 0` if it succeeded.
- 18: `compact(loop, 0.6, ...)`.
- 19: `snapshot`.
Why "intent first": the store may complete the write and be killed before the answer line is written.

#### `KURA_TEST(acknowledged_writes_survive_kill_9)`
Keeps `expected` (key to version, 0 means deleted or never written). 25 rounds:
1. Make a pipe, `fork`. The child runs `child(...)` with seed = round.
2. Parent sleeps 20 ms to 420 ms (random, sometimes it dies very early), `SIGKILL`s, `waitpid`s.
3. Reads the pipe until end. Cuts off any half last line (`lines.substr(0, rfind('\n') + 1)`).
4. Parses lines: `I` sets `unsure` and raises `next_version` past the version (so the next child never reuses a version); `P`/`D` set `expected[key]` and clear `unsure`; counts `answers`.
5. Reopens the store in the parent. If `unsure`'s key has no expected entry, it is expected 0.
6. For each expected key, reads it. `holds(state)`: state 0 means error `NotFound`; otherwise the bytes equal `pattern(size_of(state), state)`. It passes if the expected state holds, or the key is the unsure key and the unsure state holds. Otherwise prints a message and `KURA_CHECK(false)`. If the unsure state holds, `expected` is updated to it (the next round starts from what is on disk).
7. Every listed object (`list("crash", "", "", 100000)`) must read whole with `size == object.size`.
At the end `answers > 100` (so the test did real work).
Note: `kill -9` does not lose the page cache, so this proves process-crash safety, not power-loss safety (that is `power_test`).

#### `KURA_TEST(calls_in_the_air_survive_kill_9_during_snapshots)`
30 rounds of `run_lanes`, killed after 30 to 430 ms. Every other round runs without fsync, so quick that the kill comes in the middle of a snapshot nearly every time. A thread reads the pipe meanwhile, the lanes would fill it. After each kill `LaneBook::check` on the opened store.

### `Kura/tests/disk_full_test.cpp` — a full disk holds changes until there is room

#### constants and helpers
- `kLoop`: loop options with `.entries = 256, .buffer_count = 16, .buffer_size = 2048`.
- `small(path)`: chunk 64 KiB, segment 1 MiB.
- `limit_files(bytes)`: `getrlimit`/`setrlimit` on `RLIMIT_FSIZE`: the biggest size a file of this process may grow to. This fakes "no more room": writes past it fail with an error instead of killing the process (the test ignores `SIGXFSZ`).
- `log_size(folder)`: the largest file size in `<folder>/log` (so the limit can be set exactly at the current log size).
- `image_of(folder)`, `write_image(files, folder)`: read every file of a store into memory and write them somewhere else, a crash image that needs no room on the disk while it is taken.

#### `KURA_TEST(a_full_disk_holds_changes_until_it_has_room)`
1. Make a bucket and two objects `kept` and `gone`.
2. Ignore `SIGXFSZ`, set the file limit to the current log size (the log cannot grow).
3. Start `remove("saves", "gone")`. The delete record cannot reach the log, so the store waits and retries; the callback must not be called yet.
4. After 500 ms (timer `meanwhile`): check the delete has not answered; then `remove("saves", "kept")` must be refused at once with `Error::Io` ("nothing new is taken while a record waits").
5. After 1500 ms (timer `room`): lift the limit (`RLIM_INFINITY`).
6. `drive` until the first delete answers. It must have succeeded and taken at least 1500 ms.
7. The store goes on: `gone` is `NotFound`, `kept` exists, a new put works.
8. Close and reopen: `gone` still gone, `kept` and `after` exist. So the delete, and what came after it, are in the log.
Side effect: it changes `RLIMIT_FSIZE` of the test process; on failure the limit may stay lowered, but the process aborts anyway.

#### `KURA_TEST(a_disk_that_stays_full_breaks_nothing)`
With `log_tries` at 2 a delete without room gives `NoSpace` after two seconds, and so do a new bucket and a snapshot. Then the limit goes, and the same store takes changes again without a restart. After a restart the delete is there.

#### `KURA_TEST(a_store_that_is_dropped_on_a_full_disk_writes_nothing_later)`
The store goes while the record of a delete is being tried again. The caller gets its failure, another store opens the folder at once and works in it, and a second later nothing of the first one has come into the log.

#### `KURA_TEST(new_objects_leave_room_for_the_rest)`
`room_of_disk` plays a nearly full disk with a reserve of 1 MiB: puts stop first, then objects without bytes and new buckets, deletes never.

#### `KURA_TEST(compaction_works_with_the_room_there_is)`
Three segments with more and more alive in them. Without room only the dead one goes, with room for two copies the next one, and `NoSpace` when nothing fits.

#### `KURA_TEST(a_segment_stays_until_the_log_let_go_of_it)`
The record of a delete waits for room while a compaction finds its segment empty. The file must stay until the record is written. When the compaction answers, the test reads every file of the store into memory (`image_of`), which is what a crash would leave then, and opens a second store from it (`write_image`): the delete has to be there. The delete and the compaction wait for the same fsync, so their answers come in any order and the test waits for both.

### `Kura/tests/power_test.cpp` — power cut and failed-fsync tests (needs FUSE)

Built only when `fuse3` is found. The macro `KURA_POWERCUT_FS` (set by CMake) holds the path of the `powercut_fs` binary. It also uses `posix_spawn`, `fusermount3` and the `mountpoint` command, so those must exist on the machine.

#### anonymous `options(path)` and `size_of(version)`
Same as in `crash_test.cpp`.

#### `run(arguments)`
Runs a program by name (`posix_spawnp`), with its stderr redirected to `/dev/null` (a busy mount is retried, and its complaints would fill the output), waits with `waitpid`, returns the exit code, or -1 if the spawn failed or it did not exit normally.

#### `mount(state, point, seed)`
Starts the `powercut_fs` daemon as `powercut_fs <state> <seed> <point> -f -s` (`-f` foreground, `-s` single thread) with `posix_spawn`. Then up to 200 times (20 ms apart, about 4 s) runs `mountpoint -q <point>`; the mount is ready when the folder belongs to another file system. Returns the daemon pid. If never ready, `KURA_CHECK(false)`.

#### `cut_power(daemon, point)`
The power cut itself: runs `fusermount3 -u <point>` until it succeeds (up to 200 tries, 20 ms apart; the killed process can hold the mount a moment while the kernel closes its ring), then `waitpid` for the daemon. When the daemon is unmounted, its `destroy` callback (`stop` in `powercut_fs.cpp`) writes the "disk" to the state folder.

#### `child(path, out, first_version, seed)`
Same random writer as in `crash_test.cpp` (the same `I/P/D` lines, same action mix).

#### `flood(path, out, first_version)` (`[[noreturn]]`)
Opens a store, makes the bucket `crash`. Then keeps 16 "lanes" of puts in the air at once: `issue` takes the next version, key `c<version>`, writes with `put_bytes`; in the callback it writes `P` or `F` (failed) to the pipe, and only a successful put issues the next one (after a failure the lane stops, "the store is broken then"). Then drives forever and `_Exit(0)` (never reached normally; the parent kills it).

#### `KURA_TEST(a_failed_fsync_breaks_no_promise)`
Goal: no put that was answered as kept may be lost, even when an fsync fails (the Linux behaviour where the failed pages are marked clean and the next fsync says yes). 12 rounds. Each round: set env `POWERCUT_FAIL_SYNC` to a random number 4 to 63 (the n-th fsync fails), mount, then `unsetenv`. Fork `flood` into the mount. Sleep 800 ms to 1500 ms, `SIGKILL` the child, `cut_power`. Parse the pipe: every `P` goes into `kept`; `F` marks the round as failed; `next_version` jumps by 1000 past the biggest version seen. If the state folder has no `store`, `kept` must be empty. Otherwise open the store from the state folder (the disk alone) and every kept key must read exactly `pattern(size_of(v), v)`. At the end `failed_rounds > 0` (so the fault really happened).

#### `KURA_TEST(acknowledged_writes_survive_a_power_cut)`
20 rounds. Mount (seed `round*31+5`), fork `child`, sleep 300 ms to 1800 ms, `SIGKILL`, `cut_power` (everything that lived only in the fake page cache is lost, except a random part). Parse lines exactly as in the crash test. If there is no `store` folder yet then `answers` must be 0. Reopen from the state folder, apply the same "expected or unsure" check. Difference from the crash test: a missing key may also be `BucketNotFound` (the bucket itself may be lost if it was never fsynced before any answer... (unclear: the test only allows this error; it does not say why)). The list is walked only if `list` succeeds. At the end `answers > 50`.

#### `KURA_TEST(calls_in_the_air_survive_a_power_cut_during_snapshots)`
20 rounds of `run_lanes` on the fake file system, then the power cut and `LaneBook::check`. This is the test that finds a snapshot that takes its place too early: before the segments of small objects are on the disk, for example.

### `Kura/tests/powercut/powercut_fs.cpp` — the fake file system that forgets (FUSE program)

A standalone program (not a test). It is a FUSE file system that keeps everything in memory and behaves like the page cache in front of a disk. A FUSE file system is a user-space program that the kernel calls for every file operation on a mount point. Only fsynced data reaches the "disk" (a state folder). A directory entry (a name) reaches the disk only after its folder is fsynced. Unmounting is the power cut: it writes the state folder, keeping a random part of the unsynced writes.

Usage: `powercut_fs <state folder> <seed> <mount point> [fuse options]`. The state folder is read at mount and rewritten at the cut. With env `POWERCUT_FAIL_SYNC=n` the n-th fsync of a file fails with `EIO`.

All state is global, guarded by one `std::mutex mutex` (every operation takes `std::scoped_lock`). Run single threaded with `-s` anyway.

#### `struct Write`
One write after the last fsync: `truncate` (bool), `offset`, `bytes`. With `truncate` the `bytes` is empty and `offset` is the new size.

#### `struct Node`
A file or folder: `folder`, `data` (what a reader sees now), `durable` (what the disk has), `pending` (the writes after the last fsync, in order). `NodePtr` is a `shared_ptr<Node>`.

#### globals
- `live`: path to node, the names a reader sees now.
- `durable`: path to node, the names the disk has.
- `handles`, `next_handle`: file handle number to node (the `fh` of an open file), starts at 1.
- `state`: the state folder path.
- `dice`: `mt19937_64` seeded from the argument.
- `fail_at`: the fsync number that fails (0 = none). `syncs`: counted fsyncs.

#### `parent_of(path)`
The folder part of a path (`/` for top level files).

#### `find(path, info)`
Finds a node by handle (`info->fh`) first, else by path in `live`. Null when missing. The handle lookup means an open file still works after it was renamed or unlinked.

#### `remember(node)`
Gives a new handle number to a node and returns it.

#### `write_into(data, offset, bytes)`
Writes bytes into a string at an offset, growing it with zeros when needed (a sparse-style write).

#### `load(folder)`
Reads the state folder recursively at start. Makes the root node, and for each entry a node; files get `data` and `durable` set to the bytes. Everything loaded counts as durable (it was on the disk before). Puts nodes in both `live` and `durable`.

#### `cut()`
The power cut. Deletes and recreates the state folder. For each node in `durable` (so only names that were fsynced into their folder): folders are created; files start from `durable` bytes and then each pending write survives with probability 1 in 2 (`dice() % 2 == 0` skips it). A surviving truncate resizes. A surviving data write is applied in 4096-byte blocks, each block surviving with probability 3 in 4 (`dice() % 4 != 0`). So blocks reach the disk in any order and some are lost, like a torn write. Then writes the file. Side effect: it removes the state folder, so if the program dies in the middle the old state is lost (unclear: no protection against that).

#### `start(conn, config)` (FUSE `init`)
Sets `nullpath_ok = 0` (a folder sync needs its path), `hard_remove = 1`, `direct_io = 1` (no kernel page cache of its own), and zero attribute, entry and negative timeouts (so the kernel always asks).

#### `stop(private)` (FUSE `destroy`)
Called on unmount; takes the lock and calls `cut()`.

#### `getattr`
Returns the mode (`S_IFDIR | 0755` or `S_IFREG | 0644`), link count, size = `data.size()`, owner = current uid and gid, block size 4096, block count. `-ENOENT` if missing.

#### `readdir`
Lists `.`, `..` and every `live` name whose parent is the folder. It scans the whole map each time (slow but simple).

#### `make_folder` (`mkdir`)
Creates a folder node in `live` only (not durable until the parent is fsynced). `-EEXIST` if it exists.

#### `create`
Creates a file node in `live` if missing, or with `O_EXCL` on an existing one returns `-EEXIST`. Gives back a handle. Note: an existing file without `O_EXCL` is reused and not truncated here (the kernel passes `O_TRUNC` via a separate path, unclear).

#### `open`
`-ENOENT` if missing. With `O_TRUNC` on a file: clears `data` and records a truncate-to-0 pending write. Returns a handle.

#### `release`
Forgets the handle.

#### `read`
Reads from `data` (what a reader sees now, including unsynced writes). Returns 0 at or past the end, else copies up to `size` bytes.

#### `write`
Writes into `data` and pushes a pending `Write` with a copy of the bytes. Returns the size. Nothing touches `durable`.

#### `truncate`
Resizes `data`, pushes a pending truncate.

#### `sync` (FUSE `fsync`)
Counts fsyncs. If `fail_at > 0` and this is the `fail_at`-th: clears `pending` (the kernel marks the pages clean after the error: the readers still see the data, but it will never be written) and returns `-EIO`. Else applies every pending write to `durable` in order and clears `pending`, returns 0. So after a failed fsync, the next fsync of that file succeeds and the lost bytes are silently never on the disk: the exact trap that `nothing_is_kept_after_a_failed_fsync` and `a_failed_fsync_breaks_no_promise` guard against.

#### `sync_folder` (FUSE `fsyncdir`)
Makes the names of that folder durable: erases from `durable` every direct child of the folder, then copies every direct child of `live` into `durable`. (A file's bytes stay what they were: it points to the same node.) `-EINVAL` with a null path. This is why Kura must fsync a folder after creating or renaming a file in it.

#### `remove_file` and `remove_folder` (`unlink`, `rmdir`)
Erase the name from `live` only (the disk still has it until the folder is fsynced). `-ENOENT` if missing. `remove_folder` does not check the folder is empty (unclear: no emptiness check).

#### `rename`
Moves the node in `live` from one name to another. The flags argument is ignored. Does not move children of a renamed folder (unclear: Kura renames files only, as far as these tests show).

#### `statfs`
Fakes a big free disk (`1 << 24` blocks of 4096, half free), name max 255.

#### `set_times` (`utimens`)
Does nothing and returns 0.

#### `fallocate`
Only `mode == 0` that grows the file: resizes `data` and records a pending truncate to the new size (that models the size change as a pending write). Returns 0.

#### `main`
Needs at least 3 arguments (state, seed, mount point), else prints usage and returns 1. Makes `state` absolute, seeds `dice`, reads `POWERCUT_FAIL_SYNC` into `fail_at`, creates the state folder, `load`s it, fills the `fuse_operations` table, builds the fuse argument list (program name plus everything after the third argument, so the mount point and options), and returns `fuse_main`.

### `Kura/benchmarks/store_bench.cpp` — measures one store on a real disk

Usage: `store_bench <empty folder on the disk to measure> [threads]` (default 4 threads). Every write is answered only after fsync, unless env `BENCH_NOSYNC` is set (then `.sync = false`, showing the limit of everything that is not the disk). Built by the root `CMakeLists.txt` as target `store_bench`; nothing runs it automatically.

#### constants (anonymous namespace)
`kSmallPerThread` 20000 small writes per thread, `kSmallSize` 4096 bytes, `kSmallInFlight` 64, `kLargePerThread` 32 large objects per thread, `kLargeSize` 8 MiB, `kLargeInFlight` 4, `kReadPiece` 1 MiB.

#### `drive(loop, done)`
Same as the test one: a 1 ms keep-awake timer and `loop.wait()` until `done`.

#### `put_many(loop, store, prefix, count, size, in_flight)`
Writes `count` objects of `size` bytes into bucket `bench`, keys `prefix + number`, keeping `in_flight` puts in the air. A `next` lambda starts one put; its callback counts the answer, sets `done` when all are answered, and starts the next. On any error it prints `put failed: ...` and `std::exit(1)`. The shared bytes are one `shared_ptr<string>` of `'k'`.

#### `read_many(loop, store, prefix, count)`
Reads the `count` objects one by one, each in pieces of 1 MiB with `reader->read`, using `drive` between pieces. Adds the byte counts and returns the total. Exits on error. Because reads check the checksum of every chunk, the speed includes that.

#### `on_threads(threads, step)`
Starts `threads` `std::jthread`s, each with its own `Loop` (256 entries) and runs `step(loop, thread)`. `workers.clear()` joins them all, so the returned time (seconds) is the time of the slowest one.

#### `main`
1. Needs the folder argument. Threads from argv[2] (atoi) or 4.
2. Opens a store with `path = argv[1]` on a loop and creates the bucket `bench`.
3. Small write phase: all threads do `put_many` with 20000 x 4096 bytes, 64 in flight, prefix `small/<thread>/`.
4. Large write phase: 32 x 8 MiB, 4 in flight, prefix `large/<thread>/`.
5. Read phase: each thread reads back its own large objects.
6. Prints threads, small writes per second, large write MB/s, read MB/s (and total MB read).
Edge cases: a non-empty folder would mix old data in (the usage says "empty folder"); `atoi` of a bad number gives 0 threads, which would divide by zero (unclear: not checked).

## Settings, constants and limits

| Name | Value | Meaning |
|---|---|---|
| `KURA_WATCHDOG` (env) | seconds | `alarm()` in `main`: kills a hung test binary so stacks show where it waits |
| `KURA_POWERCUT_FS` (compile define) | path of `powercut_fs` | which FUSE binary `power_test` starts |
| `POWERCUT_FAIL_SYNC` (env) | n | the n-th fsync in the fake file system returns `EIO` |
| `BENCH_NOSYNC` (env) | any | benchmark turns fsync off |
| CTest `TIMEOUT` | 300 s | per test binary |
| `kLoop` (store_test, disk_full_test) | entries 256, buffer_count 16, buffer_size 2048 | loop options |
| `small()` options | chunk 64 KiB, segment 1 MiB | store options in store_test and disk_full_test |
| crash/power `options()` | chunk 32 KiB, segment 512 KiB, `snapshot_after` 64 KiB | small so compaction and snapshots happen |
| `size_of(version)` | `version * 7919 % 150000` | object size in crash tests |
| crash rounds | 25 (sleep 20-420 ms), `answers > 100` | crash_test |
| power rounds | 20 (sleep 300-1800 ms), `answers > 50` | power_test cut test |
| lane rounds | 30 kills (30-430 ms), 20 power cuts; 12 lanes with 6 keys each | crash_test, power_test |
| failed fsync rounds | 12, fail at 4..63, sleep 800-1500 ms, 16 lanes | power_test fsync test |
| key space in crash tests | `k0..k39`, bucket `crash` | |
| `cut()` survival chance | pending write 1/2; 4096-byte block 3/4 | in `powercut_fs` |
| `fuse_config` | `direct_io=1`, `hard_remove=1`, `nullpath_ok=0`, timeouts 0 | in `start` |
| key limits tested | 1 to 1024 bytes | `buckets_have_rules` |
| bench sizes | small 4096 B x 20000/thread (64 in flight); large 8 MiB x 32/thread (4 in flight); read piece 1 MiB; default 4 threads | `store_bench.cpp` |

## Things that bite

- `KURA_CHECK` aborts the process. One failing check kills every later test in that binary and leaves the `TempFolder` behind (the destructor does not run on `abort`).
- A hang is a bug, not a failure message: `wait` and `drive` loop forever if a callback never fires. Use `KURA_WATCHDOG` while debugging; CTest kills at 300 s.
- `drive` needs its 1 ms timer: a post from another loop does not keep a loop alive.
- `/tmp` is often memory (tmpfs), where fsync is free. Tests that depend on fsync time (`a_loop_that_stops_leaves_no_one_waiting`) use `TempFolder(".")` to get a real disk.
- In the crash tests the intent line must be written before the call. The "unsure" key may be in either state; keep updating `expected` from what the disk shows, or the next round fails.
- `next_version` must always go forward (crash test +1, failed fsync test +1000) or a new child could write the same version number with other bytes.
- The parent must drop the last half line of the pipe. A killed child can leave a partial line.
- `power_test` needs fuse3 dev files, `fusermount3`, `mountpoint` and permission to use `/dev/fuse`. Without pkg-config fuse3 the test is simply not built, so a CI machine can skip the most important durability test without any warning.
- `powercut_fs` models a directory entry as durable only after `fsyncdir`. Kura code that creates or renames a file and forgets to fsync the folder fails here, not on tmpfs.
- `a_segment_number_is_never_given_twice` and `small_objects_survive_a_lost_segment` encode design rules of the engine (the log repairs segments; segment numbers are never reused). Changing those rules breaks them on purpose.
- `store_test.cpp`, `walk_test.cpp`, `record_test.cpp`, `disk_full_test.cpp` and `checksum_test.cpp` include private headers from `../src` (`engine.hpp`, `encoding.hpp`, `checksum.hpp`, `chunk.hpp`); moving or renaming them breaks the tests.
- The hooks of the engine (`failing_syncs`, `room_of_disk`, `log_tries`, `before_step`) are global: a test that sets one puts it back.
- `disk_full_test` lowers `RLIMIT_FSIZE` for the whole process; keep it in its own binary.
- The benchmark exits the process on any error and expects an empty folder.

## How to change it

1. Add a new test to an existing binary: open `Kura/tests/store_test.cpp` (or the file that fits), write `KURA_TEST(my_new_rule) { TempFolder folder; Loop loop(kLoop); auto store = open_store(loop, small(folder.path())); ... }`. Use `wait<...>()` around every callback call and `KURA_CHECK` for checks. It is registered and run automatically; no CMake change needed.
2. Add a new test binary: create `Kura/tests/my_test.cpp` including `support.hpp`, with `KURA_TEST`s, and add `kura_add_test(my_test my_test.cpp)` to `Kura/tests/CMakeLists.txt`. `main` comes from `support.cpp`, so do not write your own `main`.
3. Add a new fault to the fake disk: in `Kura/tests/powercut/powercut_fs.cpp` add state (like `fail_at`), read an env variable in `main`, apply it in the matching FUSE function (as `sync` does for `POWERCUT_FAIL_SYNC`), then set the env in `power_test.cpp` before calling `mount` and unset it after, as `a_failed_fsync_breaks_no_promise` does. If the engine needs a new FUSE operation, add it to the `fuse_operations` table in `main`.
4. Add a new random action to the crash tests: add it to `Lane` in `support.cpp`, both lane tests get it; write an `I` line before and a result line after. For the tests with one call at a time edit `child` in both `crash_test.cpp` and `power_test.cpp` (they are copies; keep them equal). An action that a snapshot or a compaction can meet half way also belongs into `Model` in `walk_test.cpp`.
5. Add a benchmark phase: in `Kura/benchmarks/store_bench.cpp` write the step as a lambda for `on_threads`, then print its result at the end of `main`. Reuse `put_many` and `read_many`.
