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
   |  '---------> chunk.*    header and block checksums   checksum.* crc32c, Sha256   encoding.hpp Encoder/Decoder
   v
  Tsunagi: Loop, Timer, fs::File   -->  <path>/data/*.seg, log/*.log, snapshot
        ^
  syncer_ and keeper_ (worker.*: each a thread with its own Loop, 64 entries, hourly no-op Timer):
  the first runs the fsync rounds, the second writes the snapshots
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
Store::get -> Engine::get [lock] take the shared object [unlock] check range and sizes [lock] hold the segments of the range
ObjectReader::read -> chunk of the position -> more than half of it wanted: read the WHOLE chunk, check crc32c
                                            -> a small part: read the block checksums behind it, then only the 16 KiB blocks it touches
                   -> cache it -> copy bytes -> answer count (0 = end)
```

Open after start or crash:

```
Store::open -> Engine::open (check Options)
  OpenTask: make_folders -> open_folders -> list (delete snapshot.tmp)
         -> open_segments -> read_snapshot (decode_snapshot)
         -> read_logs, for each log: replay -> apply, then repair (rewrite its inline chunks)
         -> sync_repaired -> start_log (new empty log)
  -> callback(Store)
```

Snapshot:

```
snapshot (on the keeper): open_log (new log) -> note the last sequence -> the uploads, then a walk over the objects,
          256 at a time under the lock and encoded without it -> snapshot.tmp in pieces of 1 MiB
          -> sync_data + request_log_sync (every change the walk may have seen is on the disk) -> fsync
          -> rename to snapshot -> fsync root folder -> delete covered old logs
```

The file is not a picture of one moment: it holds some of the changes that came during the walk and misses others. The log since its start brings all of them, and a replay that meets a change the file already holds ends in the same memory.

Compaction:

```
compact -> forget uploads older than upload_lifetime -> choose (live < size * live_below, the emptiest first)
        -> walk (find their chunks, a few objects at a time)
        -> for each segment: do the copies fit on the disk -> copy up to 1024 chunks or 32 MiB (check CRC)
              -> sync_data, one Relocate record -> the next batch
              -> drop: wait until the log is on the disk, unlink the segment
        -> fsync data folder
```

Multipart: `begin_upload` (BeginUpload) -> `put_part` writers (PutPart) -> `complete_upload` (CompleteUpload: chunk lists are joined, no bytes copied) or `abort_upload` (AbortUpload).

## State and where it lives

- Memory (all guarded by `Engine::mutex_`): `buckets_` (bucket to key to `shared_ptr<const Object>`), `uploads_`, `changes_` (history for replicas) and `changes_floor_`, `object_count_` and `object_bytes_`, `sequence_`, `segments_` with `size`, `live`, `upload_refs`, `leases`, `logs_`, the sync states `data_sync_` and `log_sync_`, `log_writes_`, and the flags `broken_`, `stalled_`, `compacting_`, `snapshotting_`, `replaying_`.
- Files under `Options::path`: `data/%08x.seg` (chunks), `log/%016x.log` (records), `snapshot` (and a temporary `snapshot.tmp`). The root, `data` and `log` folders are kept open to fsync new file names.
- Database: none. The log and the snapshot are the database.
- Disk formats that must not change: `RecordType` numbers (1 to 10), chunk magic `0x3148484b`, block checksums behind a chunk above 64 KiB (magic `0x4248484b`, optional: a reader without them reads the whole chunk), `kSnapshotMagic`, `kSnapshotVersion` (1). A snapshot can name a bucket many times, each time with some of its objects. Log record: `u32` body length, `u32` CRC-32C of body, body = type byte + `u64` sequence + payload. Numbers are little endian.
- A writer holds its pending chunk, it takes memory as bytes come and `chunk_size` at most. A reader holds the bytes of one chunk until its range needs no more of them.

## Threads and locks

- Any thread may call `Store` with its own `Loop`. Callbacks come back on the loop that was passed. Writers and readers belong to the loop they were made on and allow one call at a time (`Error::Busy` otherwise).
- One mutex, `mutex_`, guards the engine state. Rule: no callback and no file call runs under it; code copies what it needs, unlocks, then calls out. No walk over all objects runs under it either: `next_objects` takes 256 at a time. Objects in the memory never change, a new version takes the place of the old one, so code that holds one reads it without the lock.
- The engine starts two threads in its constructor (`Worker`, each with its own `Loop` plus an hourly no-op `Timer`, a posted job alone would not keep `run()` alive). `syncer_` runs the fsync rounds, so a stopped caller loop cannot leave other loops' waiters unanswered. `keeper_` writes the snapshots, so the commit that starts one doesn't wait for it, and tries failed log records again. Waiters are answered on their own loops with `run_on`, a loop has to live until its callbacks came.
- `Store::~Store` ends the keeper (`Engine::close`) and gives up a record that waits for room: after it nothing of the store works in the folder on its own, and another store can open it at once. Writers that are still open keep the engine and can finish. A `Worker` lets its loop turn until the kernel has nothing of it, then joins. If the last owner is a function on that thread itself, it detaches instead.
- Order of safety: segment data fsync before the log record (except inline objects), log fsync before the answer, folder fsync after creating or removing a file. A segment is unlinked only after the record that let go of its last bytes is on the disk.
- Each `Lease` keeps its segment out of compaction while a writer has unfinished chunks there.

## How it fails and recovers

- Crash or power cut: `Engine::open` reads the snapshot, replays the logs in order and stops at the first torn record (bad length or CRC). A torn tail stays; new records go to a new log. Records have numbers without a gap from one log to the next, so records that are missing at the end of a log are noticed at the next one (`Engine::count_hole`) and counted in `unread_records`.
- Inline chunks: replay collects `Repair` items and `OpenTask::repair` writes them back, because the segment may have lost them.
- Log write failure (for example a full disk): the same record is tried again at the same offset, one second apart (`kLogRetryEvery`). Meanwhile new commits are refused (`stalled_`, `Error::Io`). After `log_tries` (60) tries the caller and everyone behind the record get `Error::NoSpace`. Without room the tries go on, and the store takes changes again once there is some. A failure of another kind sets `broken_` then.
- Before the disk is full: new objects stop with `Error::NoSpace` while `keep_free` is still left. Records of new things may use half of that, snapshots and compaction three quarters, deletes all of it.
- A snapshot that fails removes its `snapshot.tmp`, the old logs stay, and the next one waits a minute.
- fsync failure: `broken_` is set at once, all waiters get `Error::Io`. After a failed fsync the next one could say yes for pages the kernel dropped, so nothing new is promised. Only reopening fixes it.
- A snapshot that fails to decode, or a log record that is whole but that no store could have written, stops opening with `Error::Corrupt`.
- A bad chunk CRC on read gives `Error::Corrupt`, like an object whose size doesn't fit its chunks or whose chunk ends behind its segment. Compaction leaves a chunk that fails its CRC in place.
- A dropped writer or reader is silent: no callback arrives. Its written bytes become garbage that compaction takes back.
- A reader that holds a segment keeps reading even after compaction removed the file.

## Security boundaries

- Kura trusts its caller for who may touch which bucket (no accounts or permissions inside Kura). It checks input shape only: bucket names (3 to 63 of `a-z 0-9 . -`, not starting or ending with `.` or `-`), keys (1 to 1024 bytes, no NUL), metadata (at most 2048 bytes in total), part numbers, ranges (with overflow-safe checks), object size (`max_object_size`).
- It trusts nothing from the disk: every chunk, record and the snapshot carries a CRC-32C; a bad one is `Corrupt` or ends the replay. What a record says is checked too (lengths, places of chunks), and no memory is taken for a length that its segment can't have.
- Upload ids are 16 random bytes from `std::random_device` as 32 hex characters. The id alone gives the right to write to an upload; `find_upload` tells a caller which bucket and key it belongs to.
- Limits: `max_buckets`, `max_uploads`, `upload_lifetime`, 10000 parts, `max_object_size` for the parts together, 10000 entries of one page.
- Files are created with `exclusive`, so an existing file is never reused. Files of the store are opened with `no_follow`, and symlinks and strange names in its folders are ignored (`list_files`). Only `path`, `data` and `log` themselves may be symlinks.
- (unclear: the SHA-256 etag is for content naming, not for security checks; no code treats it as a secret.)

## Performance limits

- Memory per open writer grows with its bytes up to about `chunk_size` (default 1 MiB). A read of most of a chunk loads all of it under one CRC, a small range loads the 16 KiB blocks it touches. Chunks up to 64 KiB, and those an older version wrote, are always read whole.
- Group commit: a burst of writes pays for one fsync. Small objects need one fsync of the log instead of two.
- `crc32c` uses SSE4.2 on x86-64 when the CPU has it, else tables (slicing by 8).
- Snapshot and compaction walk every object, but hold the lock for 256 of them at a time. With 300000 objects another thread waits 2 to 4 ms at most.
- Index lives fully in memory. Log replay time grows with the log, which is bounded by `snapshot_after` (default 64 MiB, inline bytes count 1/16 via `kInlineWeight`).
- History for replicas is bounded by `kept_changes` (100000) and by 32 MiB of names; older asks get `Error::TooOld`.
- Defaults: `segment_size` 1 GiB, `max_object_size` 64 GiB.

## How it is tested

Tests live in `tests/` and are described in [tests/ARCHITECTURE.md](../tests/ARCHITECTURE.md).

- `tests/checksum_test.cpp`: `crc32c` and `Sha256` against standard values.
- `tests/store_test.cpp`: the API (buckets, objects, streaming, ranges, uploads and their limits, listing, restart, changes, corruption, torn log, compaction, dropped writers, many loops, stopping loops, lost segment, segment numbers, failed fsync, stray files and symlinks).
- `tests/walk_test.cpp`: snapshots and compactions while the store changes between their steps, crash copies from the middle, a store dropped during a snapshot.
- `tests/record_test.cpp`: logs with records that no store wrote, records changed at random, records behind a broken one and records missing between two logs.
- `tests/crash_test.cpp`: `kill -9`, one call at a time and with many calls in the air during snapshots.
- `tests/disk_full_test.cpp`: a disk that is full for a while and for long, the reserve, compaction with little room, a segment that waits for the log.
- `tests/power_test.cpp`: power cuts through a FUSE file system, and a failed fsync.
- `benchmarks/store_bench.cpp`: speed on a real disk, run by hand.
- A build with the address and undefined behavior sanitizers is available with `KURA_SANITIZE`, one with the thread sanitizer with `-DCMAKE_CXX_FLAGS=-fsanitize=thread`.

## How to add or change

- New public function: declare it in `include/kura/store.hpp`, write the logic in `Engine` (`src/engine.hpp`, `src/engine.cpp`), add a forwarder in `src/store.cpp`. If it changes data, go through `Engine::commit`.
- New log record type: add a value to `RecordType` with the next number (11), handle it in `Engine::apply` (check what it decodes, and make sure that applying it twice ends in the same memory: a snapshot may hold its change already), call `remember` if replicas must see it, keep `count_chunks` right, add it to the snapshot only if state needs it. Add tests in `tests/store_test.cpp`, `tests/walk_test.cpp` and a crash test. Old stores must still open.
- New error: add it at the end of `enum class Error` and add a case in `describe` (`src/store.cpp`).
- New option: add the field with a default in `Options`, check it in `Engine::open` (`src/open.cpp`) if it has rules, read it through `options_`.
- Change the snapshot layout: bump `kSnapshotVersion`, edit `SnapshotTask` and `decode_snapshot` together, keep the old version readable, and remember that an older Kura can't open the new one.
- Change which segments are compacted: edit `CompactTask::choose` only.
- New step in opening: add a method to `OpenTask`, call it from the step before, use `fail(...)` on errors and take `mutex_` when touching engine state.
- Never run a callback under `mutex_`, never walk all objects under it, and never change an object that is already in the memory.
