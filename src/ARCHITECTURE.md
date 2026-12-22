# Architecture of Kura core

Kura is the object store of Ansekai (the game backend platform). It is a C++23 static library built on Tsunagi (the io_uring network and file engine; a `Loop` is one event loop on one thread). It keeps objects in buckets on one disk. Detail per function: [part 1](../guide/en/kura-core/part-1.md) and [part 2](../guide/en/kura-core/part-2.md). Index: [README](../guide/en/kura-core/README.md). Tests: [tests/ARCHITECTURE.md](../tests/ARCHITECTURE.md). Turkish: [ARCHITECTURE.tr.md](ARCHITECTURE.tr.md).

## The parts and how they talk

```
 caller (Ansekai storage.cpp, routes.cpp, cache.cpp)
        |  every call takes a Loop and a callback
        v
  store.cpp   Store      thin forwarder, describe(Error)
        |
        v
  engine.cpp  Engine  <---- engine.hpp (structs, RecordType, fields)
   |  |  |  \
   |  |  |   '--> open.cpp   Engine::open + OpenTask (rebuild memory at start)
   |  |  '------> io.cpp     WriterCore / ReaderCore (stream bytes in and out)
   |  '---------> checksum.* crc32c, Sha256   encoding.hpp Encoder/Decoder
   v
  Tsunagi: Loop, Timer, fs::File   -->  <path>/data/*.seg, log/*.log, snapshot
        ^
  sync thread (own Loop, 64 entries, hourly no-op Timer) runs fsync rounds
```

- `Store` holds one `shared_ptr<detail::Engine>`. Writers and readers hold a `WriterCore` or `ReaderCore` that points back to the engine.
- The public header `include/kura/store.hpp` only forward declares `detail` types, so users do not see internals.
- `CMakeLists.txt` globs `src/*.cpp`, links `tsunagi` publicly and OpenSSL `Crypto` privately.

## Main data flows

Put of a small object (one chunk, at most `kInlineLimit`, not a part):

```
ObjectWriter::write -> chunk filled in memory, Sha256 updated
ObjectWriter::finish -> WriterCore::flush
     Engine::allocate (room in current segment, Lease)
     write chunk (12 byte header + bytes) into the segment
     Engine::mark_written
  -> Engine::commit_put -> Engine::commit
       [lock] check -> ++sequence -> apply (memory) -> frame record -> reserve log place [unlock]
     write_log (record at its fixed offset)
     logged -> request_log_sync -> sync thread: run_log_sync -> sync_all -> finish_sync
  -> callback(ObjectInfo)  (on the caller's loop, via run_on)
  -> maybe_snapshot
```

Big object: the chunks are written first, then `sync_data` waits for the segment fsync, and only then the `Put` record is committed.

Read:

```
Store::get -> Engine::get [lock] copy info, chunk list, shared_ptr to each Segment; check range
ObjectReader::read -> find chunk (upper_bound on starts) -> read WHOLE chunk -> check size and crc32c
                   -> cache it -> copy bytes -> answer count (0 = end)
```

Open after start or crash:

```
Store::open -> Engine::open (check Options)
  OpenTask: make_folders -> open_folders -> list (delete snapshot.tmp)
         -> open_segments -> read_snapshot (decode_snapshot) -> read_logs (replay -> apply)
         -> repair (rewrite inline chunks) -> sync_repaired -> start_log (new empty log)
  -> callback(Store)
```

Snapshot:

```
snapshot: open_log (new log) -> [lock] encode_snapshot -> sync_data -> write snapshot.tmp + fsync
          -> rename to snapshot -> fsync root folder -> delete covered old logs
```

Compaction:

```
compact -> choose (segments with live < size * live_below) -> copy each live chunk (check CRC)
        -> point: sync_data, one Relocate record -> drop: erase empty segments -> remove: unlink, fsync data folder
```

Multipart: `begin_upload` (BeginUpload) -> `put_part` writers (PutPart) -> `complete_upload` (CompleteUpload: chunk lists are joined, no bytes copied) or `abort_upload` (AbortUpload).

## State and where it lives

- Memory (all guarded by `Engine::mutex_`): `buckets_` (bucket to key to `Object`), `uploads_`, `changes_` (history for replicas) and `changes_floor_`, `sequence_`, `segments_` with `size`, `live`, `upload_refs`, `leases`, `logs_`, the sync states `data_sync_` and `log_sync_`, `log_writes_`, and the flags `broken_`, `stalled_`, `compacting_`, `snapshotting_`, `replaying_`.
- Files under `Options::path`: `data/%08x.seg` (chunks), `log/%016x.log` (records), `snapshot` (and a temporary `snapshot.tmp`). The root, `data` and `log` folders are kept open to fsync new file names.
- Database: none. The log and the snapshot are the database.
- Disk formats that must not change: `RecordType` numbers (1 to 10), chunk magic `0x3148484b`, `kSnapshotMagic`, `kSnapshotVersion` (1). Log record: `u32` body length, `u32` CRC-32C of body, body = type byte + `u64` sequence + payload. Numbers are little endian.
- Writers and readers hold their own pending chunk or one cached chunk in memory (about `chunk_size` each).

## Threads and locks

- Any thread may call `Store` with its own `Loop`. Callbacks come back on the loop that was passed. Writers and readers belong to the loop they were made on and allow one call at a time (`Error::Busy` otherwise).
- One mutex, `mutex_`, guards the engine state. Rule: no callback and no file call runs under it; code copies what it needs, unlocks, then calls out.
- The engine starts one sync thread in its constructor. It has its own `Loop` plus an hourly no-op `Timer` (a posted job alone would not keep `run()` alive). Fsync rounds run there so a stopped caller loop cannot leave other loops' waiters unanswered. Waiters are answered on their own loops with `run_on`.
- The destructor posts `stop` to the sync loop and joins. If the last owner is a callback on the sync thread itself, it detaches instead.
- Order of safety: segment data fsync before the log record (except inline objects), log fsync before the answer, folder fsync after creating or removing a file.
- Each `Lease` keeps its segment out of compaction while a writer has unfinished chunks there.

## How it fails and recovers

- Crash or power cut: `Engine::open` reads the snapshot, replays the logs in order and stops at the first torn record (bad length or CRC). A torn tail stays; new records go to a new log.
- Inline chunks: replay collects `Repair` items and `OpenTask::repair` writes them back, because the segment may have lost them.
- Log write failure (for example a full disk): the same record is retried at the same offset up to `kLogTries` (60) times, one second apart (`kLogRetryEvery`). Meanwhile new commits are refused (`stalled_`, `Error::Io`). After that `broken_` is set.
- fsync failure: `broken_` is set at once, all waiters get `Error::Io`. After a failed fsync the next one could say yes for pages the kernel dropped, so nothing new is promised. Only reopening fixes it.
- A snapshot that fails to decode stops opening with `Error::Corrupt`.
- A bad chunk CRC on read gives `Error::Corrupt`. Compaction leaves a chunk that fails its CRC in place.
- A dropped writer or reader is silent: no callback arrives. Its written bytes become garbage that compaction takes back.
- A reader that holds a segment keeps reading even after compaction removed the file.

## Security boundaries

- Kura trusts its caller for who may touch which bucket (no accounts or permissions inside Kura). It checks input shape only: bucket names (3 to 63 of `a-z 0-9 . -`, not starting or ending with `.` or `-`), keys (1 to 1024 bytes, no NUL), metadata (at most 2048 bytes in total), part numbers, ranges (with overflow-safe checks), object size (`max_object_size`).
- It trusts nothing from the disk: every chunk, record and the snapshot carries a CRC-32C; a bad one is `Corrupt` or ends the replay.
- Upload ids are 16 random bytes from `std::random_device` as 32 hex characters.
- Files are created with `exclusive`, so an existing file is never reused. Strange file names in the folders are ignored (`file_number`).
- (unclear: the SHA-256 etag is for content naming, not for security checks; no code treats it as a secret.)

## Performance limits

- Memory per open writer is about `chunk_size` (default 1 MiB). A read always loads a whole chunk, because the CRC covers all of it.
- Group commit: a burst of writes pays for one fsync. Small objects need one fsync of the log instead of two.
- `crc32c` uses SSE4.2 on x86-64 when the CPU has it, else tables (slicing by 8).
- `stats()` and `choose()` walk every object under the lock, so they are slow on very large stores.
- Index lives fully in memory. Log replay time grows with the log, which is bounded by `snapshot_after` (default 64 MiB, inline bytes count 1/16 via `kInlineWeight`).
- History for replicas is bounded by `kept_changes` (100000); older asks get `Error::TooOld`.
- Defaults: `segment_size` 1 GiB, `max_object_size` 64 GiB.

## How it is tested

Tests live in `tests/` and are described in [tests/ARCHITECTURE.md](../tests/ARCHITECTURE.md).

- `tests/checksum_test.cpp`: `crc32c` and `Sha256` against standard values.
- `tests/store_test.cpp`: the API (buckets, objects, streaming, uploads, listing, restart, changes, corruption, torn log, compaction, dropped writers, many loops, stopping loops, lost segment, segment numbers, failed fsync, stray files).
- `tests/crash_test.cpp`: `acknowledged_writes_survive_kill_9`.
- `tests/disk_full_test.cpp`: `a_full_disk_holds_changes_until_it_has_room`.
- `tests/power_test.cpp`: power cuts through a FUSE file system, and a failed fsync.
- `benchmarks/store_bench.cpp`: speed on a real disk, run by hand.
- A sanitizer build is available with `KURA_SANITIZE`.

## How to add or change

- New public function: declare it in `include/kura/store.hpp`, write the logic in `Engine` (`src/engine.hpp`, `src/engine.cpp`), add a forwarder in `src/store.cpp`. If it changes data, go through `Engine::commit`.
- New log record type: add a value to `RecordType` with the next number (11), handle it in `Engine::apply`, call `remember` if replicas must see it, keep `count_chunks` right, add it to the snapshot only if state needs it. Add tests in `tests/store_test.cpp` and a crash test. Old stores must still open.
- New error: add it at the end of `enum class Error` and add a case in `describe` (`src/store.cpp`).
- New option: add the field with a default in `Options`, check it in `Engine::open` (`src/open.cpp`) if it has rules, read it through `options_`.
- Change the snapshot layout: bump `kSnapshotVersion`, edit `encode_snapshot` and `decode_snapshot` together, and decide how old stores migrate.
- Change which segments are compacted: edit `Engine::choose` only.
- New step in opening: add a method to `OpenTask`, call it from the step before, use `fail(...)` on errors and take `mutex_` when touching engine state.
- Never run a callback under `mutex_`. Change `kChunkMagic` in `engine.cpp` and `io.cpp` together, or not at all. Never use `limit` 0 for `list`.
