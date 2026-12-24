# kura-core — part 2: engine.hpp, io.cpp, open.cpp, store.cpp

## What this part is

Words first. **Ansekai** is the game backend. **Tsunagi** is the network and disk engine under it, built on io_uring (a Linux way to ask the kernel for I/O without blocking). A **loop** (`tsunagi::Loop`) is one Tsunagi event loop on one thread. **Kura** is the object store, a small library that keeps files ("objects") inside "buckets" on one disk, a bit like S3. Ansekai's Storage module uses it (see `Ansekai/backend/CMakeLists.txt`, `KURA_DIR`).

This part has four files. `engine.hpp` is the private header of the engine: it lists every internal struct, the `Engine` class and its fields. `io.cpp` holds the bodies of the streaming writer and reader (`WriterCore`, `ReaderCore`) and the public `ObjectWriter` and `ObjectReader` wrappers. `open.cpp` holds `Engine::open`, the long chain of steps that reads a store folder back into memory after a start or a crash. `store.cpp` holds the public `Store` class (a thin front door that forwards each call to `Engine`) and `describe(Error)`.

The big logic (log records, sync rounds, compaction, snapshots, buckets, uploads) lives in `engine.cpp`, which is part 1 of this module. Here, entries for `Engine` members are written from the header plus what `engine.cpp` shows, kept short on purpose.

## How it works from start to finish

Storage layout on disk, under `Options::path`:

```
<path>/
  data/00000001.seg ...   segments: files full of chunks (8 hex digits)
  log/0000000000000001.log  logs: records of changes (16 hex digits)
  snapshot                 a full copy of memory, replaces old logs
```

Opening:

```
Store::open
  -> Engine::open (checks Options, strips trailing "/")
     -> OpenTask: make_folders -> open_folders -> list
        -> open_segments (one by one) -> read_snapshot -> read_logs
        -> (each log: replay, then repair rewrites its inline chunks) -> sync_repaired -> start_log
        -> Engine::open_log (new empty log) -> callback(engine)
  -> Store wraps the engine and calls the user callback
```

Writing an object:

```
Store::put -> Engine::put -> ObjectWriter (holds WriterCore)
  write(bytes)  -> bytes collect in a chunk (12-byte header + data)
                   a full chunk -> flush -> Engine::allocate -> file write -> mark_written
  finish()      -> flush last chunk -> Engine::sync_data (fsync segments)
                   -> Engine::commit_put (log record, fsync log) -> callback(ObjectInfo)
```

Reading:

```
Store::get -> Engine::get -> ObjectReader (holds ReaderCore)
  read(buffer) -> chunk of the position -> load: the whole chunk, or only the blocks of a small range
                  -> check crc32c -> copy bytes -> next call
```

A **chunk** is the unit of data on disk. Layout: magic, length (u32), crc32c (u32), then the bytes, and behind the bytes of a chunk above 64 KiB a checksum for every 16 KiB block (see `chunk.hpp` in part 1). A **segment** is a big file that chunks are appended to. A **log** is a file of records, each one a change ("create bucket", "put object"...). The **snapshot** is a periodic dump of everything in memory so a start does not have to replay a huge log.

## Files

### `include/kura/store.hpp` is covered in part 1. This part only uses its types (`Options`, `Error`, `Callback`, `ObjectInfo`...).

### `src/engine.hpp` — private header: all internal types and the `Engine` class

Everything is in `namespace kura::detail`. The header is only included by the `.cpp` files of Kura, never by users.

#### `failing_syncs` (inline `std::atomic<int>`)
A test hook. Tests set it to make that many fsyncs fail, like a disk that lost pages. The store never sets it. Default 0.

#### `room_of_disk`, `log_tries`, `before_step`
More test hooks: the free space the store believes in (below zero: ask the disk), how many failed tries of a log record its caller waits for (60), and a function that runs before every step of a walk while the lock is free.

#### `kChunkHeader` (12)
Bytes before every chunk payload: magic (4) + length (4) + crc32c (4). Defined in `chunk.hpp`. `WriterCore` leaves room for it at the front of a chunk, a `Location` points behind it.

#### `kInlineLimit` (64 KiB)
An object that has exactly one chunk and is at most this big is also copied into its log record ("inline"). Then the answer to the caller waits only for one fsync of the log, not segment then log.

#### `kInlineWeight` (16)
Inline bytes count 1/16 toward `log_since_snapshot_` (the number that decides when to snapshot), because they make replay read more but change nothing new in memory.

#### `struct Location`
Where a chunk's bytes are: `segment` (id), `offset` (points PAST the header, to the payload), `length` (payload bytes), `crc` (crc32c of payload). Has a defaulted `operator==`. Used by objects, parts, readers, writers, compaction.

#### `struct Object`
One stored object: `ObjectInfo info` plus `std::vector<Location> chunks` in order. In the memory it is a `shared_ptr<const Object>` (`ObjectMap`): it never changes, a new version takes its place, so readers, snapshots and compaction use it without the lock.

#### `struct Part`
One part of a multipart upload: `size`, 32-byte SHA-256 `hash`, `chunks`.

#### `struct Upload`
An open multipart upload: `bucket`, `key`, `PutOptions options`, `std::map<uint32_t, Part> parts` (part number to part), `bytes` (what the parts hold) and `used` (when somebody last wrote a part, or the start of the store).

#### `struct Cursor`
A place in a walk over all objects: bucket and key of the last one that `next_objects` gave.

#### `struct Segment`
A segment file. Fields: `id`, `path`, `tsunagi::fs::File file`, `size` (bytes already given out to writers), `live` (bytes that objects and parts still point to), `upload_refs` (chunks that belong to parts; compaction leaves such a segment alone), `leases` (writers that wrote here and did not finish; their chunks do not count as live yet). The engine mutex guards these numbers. Readers hold a `shared_ptr<Segment>` so compaction can drop the segment from the map without the file closing under them.

#### `struct Lease`
Holds `shared_ptr<Engine>` and `shared_ptr<Segment>`. While a lease lives, compaction stays away from that segment. The destructor `~Lease` calls `Engine::release(segment)` which decrements `leases` under the lock. Created in `Engine::allocate`, stored by the writer (`WriterCore::leases`), cleared in `WriterCore::finish` when the commit answered.

#### `struct LogFile`
A log file: `first` (its number), `path`, `file`, `size` (bytes written or reserved), `last_sequence` (highest sequence inside), `torn` (whole records lie behind a broken one, or its last records are missing). Once a snapshot covers `last_sequence`, the file is garbage; a `torn` one is kept as `.log.broken`.

#### `struct LogWrite`
A log record on its way to disk. Holds the file (of the loop that writes right now), the record text, the `LogFile`, `file_offset`, `start`/`end` (place in the global `log_position_` counter), the loop of the caller, its `callback`, `answered`, `tries`, and a `unique_ptr<Timer>` of the loop of the keeper. A write that fails (for example a full disk) is retried at the same offset, see `Engine::logged`.

#### `struct Allocation`
The answer of `Engine::allocate`: `segment`, `offset` (of the chunk HEADER), `lease`.

#### `struct SyncWaiter`
One caller waiting for an fsync: its `loop`, the number it `need`s to be durable, and its `callback`.

#### `struct SyncState`
State of one kind of sync (data or log): `durable` (everything up to this is on disk), `running` (a round is going), `waiters`. Used for `data_sync_` and `log_sync_`. The point is group commit: a burst of writes pays for one fsync.

#### `enum class RecordType : uint8_t`
Log record kinds: `CreateBucket=1`, `DropBucket=2`, `Put=3`, `Delete=4`, `BeginUpload=5`, `PutPart=6`, `AbortUpload=7`, `CompleteUpload=8`, `Relocate=9` (compaction moved a chunk), `PutInline=10` (a put that carries its chunk; replay writes the chunk again in case the segment lost it). These numbers are on disk. Never renumber.

#### `struct Repair`
A chunk found inside a `PutInline` record during replay: `segment`, `offset` (of the header), `bytes` (header plus payload, a view into the log that is being read). Filled by `replay` into `repairs_`, written back by `OpenTask::repair` before the next log is read.

#### `run_on(target, current, function)`
Declared here, defined in `engine.cpp`. If `target == current` it calls the function now; otherwise it `post`s it to the target loop. This is how sync answers get back to the loop of the caller. Not thread safe to call with a loop that has stopped.

#### `class Engine : std::enable_shared_from_this<Engine>`
The real store. Not copyable. Every public call may come from any thread with that thread's loop. A mutex `mutex_` guards the memory state. Rule in the comments: no callback runs under the lock.

Public members (one line each; bodies are in `engine.cpp` except `open`):
- `Engine(Options)`: makes two `Worker` threads, `syncer_` for the rounds of fsync and `keeper_` for the snapshots and for log records that are tried again. Why: callers' loops may stop, and a sync round started on such a loop would never answer other loops' waiters.
- `~Engine()`: the members end the two threads.
- `close()`: ends the keeper and gives up log records that wait for room, so nothing works in the folder on its own anymore. Called by `~Store`.
- `static open(loop, options, callback)`: defined in `open.cpp`, see below.
- `options()`: the `Options` by reference.
- `create_bucket`, `drop_bucket`, `buckets()`: bucket management; the first two are log commits.
- `put`, `get`, `head`, `remove`, `list`: object operations. `put` and `get` return a writer or reader at once (or an `Error`), the disk work happens later through them.
- `begin_upload`, `find_upload`, `uploads`, `put_part`, `complete_upload`, `abort_upload`: multipart upload.
- `changes(after, limit)`: change history for replicas; `Error::TooOld` if dropped.
- `compact(loop, live_below, callback)`, `snapshot(loop, callback)`, `stats()`.
- `allocate(loop, bytes, share, callback)`: gives room for a chunk in the current segment, or waits for a new segment (`room_waiters_`), opening one if nobody is yet. `NoSpace` when the disk is nearly full.
- `mark_written(segment)`: marks the segment dirty and returns a new "generation" number. `sync_data` later waits until that generation is durable.
- `sync_data(loop, generation, callback)`: group fsync of dirty segments. Generation 0 or `options.sync == false` answers at once.
- `commit_put`, `commit_part`: make an object or part visible by writing a log record.
- `release(segment)`: used by `Lease` only.

Private members:
- `Check` = `std::function<std::optional<Error>()>`.
- `commit(...)`: under one lock it checks, takes a sequence number, applies to memory, frames the record; then writes it to the log and answers after the log fsync. `broken_`, `stalled_ > 0` or no log gives `Error::Io`.
- `write_log`, `logged`, `retry_log`: write a record; a failed one is tried again every second on the loop of the keeper. Its caller gets `NoSpace` after 60 tries, without room the tries never end. A failure of another kind sets `broken_` after the same time, and the store takes no more changes until reopened.
- `apply(type, sequence, payload)`: changes memory from a record. Replay uses the same function so live and replayed states cannot differ.
- `count_chunks`, `place_object`, `drop_object`, `remember`: live-byte accounting, putting an object in the map and taking it out, keeping the `changes_` deque (`kept_changes` long; older ones raise `changes_floor_`).
- `find_object`, `hold_segments`, `next_objects`: look an object up, give a reader its segments, and one step of a walk over all objects.
- `has_room`, `old_uploads`, `abort_uploads`: the reserve on the disk, and the uploads nobody goes on with.
- `request_log_sync`, `run_data_sync`, `run_log_sync`, `finish_sync`: the group fsync machinery. A failed fsync sets `broken_` (after a failed fsync, a later one may say yes for pages the kernel dropped).
- `open_segment`, `open_log`: create a new segment or log file (`exclusive`) and fsync the folder so the name survives a crash.
- `decode_snapshot`, `replay`, `maybe_snapshot`, `start_snapshot`, `on_keeper`: snapshot and replay. `replay` stops at the first torn or bad-checksum record, counts the whole ones behind it, and gives false for a whole one that no store wrote. `count_hole` counts the ones that are missing between two logs.
- `friend struct OpenTask; friend struct CompactTask; friend struct SnapshotTask;`

Fields to know: `buckets_` (bucket to key to `Object`), `uploads_`, `changes_`, `changes_bytes_`, `object_count_`, `object_bytes_`, `sequence_` (last record number), `snapshot_sequence_`, `unread_records_` (behind a broken record of a log, or missing between two logs), `unread_before_` (of them, those the log before told), `segments_`, `current_`, `opening_segment_`, `room_waiters_`, `next_segment_`, `logs_`, `log_`, `next_log_`, `dirty_logs_`, `log_position_`, `changes_floor_`, `compacting_`, `broken_`, `stalled_`, `log_retries_`, `replaying_`, `repairs_`, `log_since_snapshot_`, `snapshotting_`, `next_snapshot_`, three folder files `root_folder_`, `data_folder_`, `log_folder_` (kept open to fsync directory entries), `syncer_`, `keeper_`, `written_generation_`, `dirty_segments_`, `data_sync_`, `log_writes_` (writes in the air; the log is durable only up to the first gap), `log_written_`, `log_sync_`.

#### `struct WriterCore : enable_shared_from_this`
State behind an `ObjectWriter`. Fields: `engine`, `loop`, `dropped` (the user object was destroyed), `busy` (a call is running), `finished`, `bucket`, `key`, `options`, `upload` and `number` (set when this is a part), `file` (of the chunk that is on its way), `chunk` (the buffer being filled, header room first), `inline_chunk`, `chunks` (locations already written), `leases`, `hash` (`Sha256`), `size`, `generation`. Methods `write`, `finish`, `flush` (see `io.cpp`).

#### `struct ReaderCore : enable_shared_from_this`
State behind an `ObjectReader`. Fields: `loop`, `dropped`, `busy`, `object` (shared, it never changes), `segments` (of the range, kept alive), `position`, `end`, `index` and `start` (the chunk of the position and its offset in the object), `file` (of the read that is running), `cache` and `cache_from` (bytes of that chunk and where they begin in it). Methods `read`, `load`, `load_chunk`, `load_blocks`, `fetch`.

### `src/io.cpp` — the streaming writer and reader

Anonymous-namespace helpers plus `WriterCore`, `ReaderCore`, `ObjectWriter`, `ObjectReader`. Callers: `Store::put`, `Store::put_part`, `Store::put_bytes`, `Store::get`, and, through those, Ansekai's `src/storage/storage.cpp` and `src/cache/cache.cpp` (they include the Kura header).

#### `fail(Error)` (private)
Returns `std::unexpected(error)`. Only shortens code.

#### `grow(chunk, more, full)` (private)
Makes room for more bytes in a chunk. It doubles, and takes the memory of a full chunk only once it holds half of one: a writer that got a few bytes and waits holds a few bytes.

#### `WriterCore::write(bytes, callback)`
Adds bytes to the object. Steps:
1. If `dropped`, return silently (no callback ever comes).
2. If `busy` or `finished`, answer `Error::Busy` or `Error::Finished`. Only one call at a time.
3. If bytes would pass `max_object_size`, answer `Error::TooLarge`. (Checked as `bytes.size() > max - size` so it cannot overflow.)
4. Make the chunk if needed, then loop: append as much as fits into the chunk, update SHA-256 and `size`.
5. When a chunk is full (payload equals `chunk_size`), set `busy`, call `flush`, and on success call `write` again with the rest. On failure it marks `finished` and answers the error.
6. If everything fit, answer success.
Edge cases: the bytes you pass must stay alive until the callback (the rest is kept as a view). Empty `bytes` succeeds at once. Example: `chunk_size` is 1 MiB, you write 2.5 MiB in one call: two chunks go to disk one after the other, 0.5 MiB stays in memory for `finish`.

#### `WriterCore::flush(done)`
Sends the current chunk to disk. If it is empty, `done(nullopt)`. Otherwise it moves the chunk out (the next bytes start a new one) and `seal_chunk` fills the header and adds the checksums of the blocks. Then `Engine::allocate` gives a place; a `File` object wraps the segment's fd without owning it (`false`) and writes at `allocation->offset`. On success: pushes the lease, pushes a `Location` (offset plus 12, because Location points past the header), sets `inline_chunk` to these bytes only if this is the first chunk, is at most `kInlineLimit`, and the writer is not a part (`upload.empty()`); otherwise sets it null. Then `mark_written` stores the generation. Errors: allocation failure passes its error (`NoSpace` on a nearly full disk); a failed write gives `Error::Io`, or `NoSpace` when there was no room. If `dropped`, callbacks stop quietly. The bytes live in the callbacks so a dropped writer does not free them under the kernel.

#### `WriterCore::finish(callback)`
Makes the object visible. Same guards as `write` (dropped, busy, finished). Sets `busy` and `finished` right away (so a failed finish cannot be retried: it sets `busy` back to false but `finished` stays true). Flushes the last chunk, then `Engine::sync_data` with generation 0 if there is an inline chunk (the log record carries the bytes) or the last generation otherwise. Then it finishes the SHA-256. For a part it builds a `Part` and calls `commit_part`. For an object it fills `Object` (bucket, key, size, etag = hex of SHA-256, content type, metadata, `created_ms` from `system_clock`, chunks) and calls `commit_put` with the inline chunk. The `answer` lambda clears `busy`, drops the leases (so the segments may be compacted now) and calls back unless dropped. Order matters: chunks reach disk before the record that points to them.

#### `ReaderCore::read(buffer, callback)`
Fills `buffer` with bytes from `position`. Guards: dropped, busy. If `position >= end` or the buffer is empty, answers 0 (end of data). It only goes forward: `index` and `start` move to the chunk of the position. If the cache has the byte at the position, it copies `min(buffer, rest of the cache, rest of the range)` and answers the count. A chunk that the range needs no more bytes of leaves the cache at once, so a reader that waits for a slow peer holds nothing. Otherwise `load` fills the cache and `read` runs again. One call may return fewer bytes than the buffer: call again until 0. Range reads work because `Engine::get` set `position` and `end`.

#### `ReaderCore::load(done)`, `load_chunk`, `load_blocks`
Decides what to read. A range that needs more than half of a chunk, or a chunk without block checksums, reads all of it under its one checksum (`load_chunk`). A small part reads the block checksums behind the chunk first and then only the 16 KiB blocks it touches (`load_blocks`), so a range of 1 byte costs one block and not a chunk of 1 MiB. When the block checksums are not there (an older version wrote the chunk) or broken, it falls back to the whole chunk. A checksum that does not match gives `Error::Corrupt`.

#### `ReaderCore::fetch(from, size, done)`
Reads bytes of the current chunk or behind it from its segment. Null when the segment ends before them, `Error::Io` when the read failed, silence for a dropped reader.

#### `ObjectWriter` constructor, move constructor, move assignment, destructor
The constructor takes a core. Move constructor is defaulted. Move assignment first marks its old core `dropped`, then takes the new one. The destructor marks the core `dropped`. Effect: dropping a writer stops everything; its bytes become garbage for compaction. Nothing is written to the log, so the object never appears.

#### `ObjectWriter::write`, `ObjectWriter::finish`
Forward to the core. Calling on a moved-from writer would crash (null `core_`) (unclear: no check in the code).

#### `ObjectReader` constructor, move constructor, move assignment, destructor
Same pattern as the writer.

#### `ObjectReader::info`, `remaining`, `read`
`info()` returns the object info. `remaining()` is `end - position`. `read` forwards to the core.

### `src/open.cpp` — opening a store folder

#### `file_number(name, digits, ending, number)` (private template)
Checks that a file name is exactly `digits` hex digits plus `ending` and parses the number with `from_chars` base 16. Anything else in the folder (someone's stray file) is ignored. Used for `*.seg` (8 digits) and `*.log` (16 digits).

#### `list_files(folder, digits, ending, files)` (private template)
Collects the files of a folder whose names the store gave, sorted by number. Folders and symlinks with such a name are not among them. False when the folder can't be read.

#### `size_of(file)` (private)
The size of an open file with `fstat`, empty if it is not a regular file.

#### `struct OpenTask`
Lives in `kura::detail`. Opening is a chain of async steps on one loop; this struct holds what they share: `loop`, `engine`, `callback`, `segments` (id, path), `logs` (number, path), `has_snapshot`, `repaired` (ids of segments rewritten). Each step calls the next from its callback. It is a friend of `Engine`, so it touches private fields; the steps that change engine state take `mutex_`.

- `fail(error)`: moves the callback out and answers with the error. After a fail the chain stops.
- `make_folders(paths)`: makes each directory in order (`root`, `root/data`, `root/log`). "Already exists" is fine; other errors give `Error::Io`. Then `open_folders`.
- `open_folders()`: opens the root, data and log folders (as directory fds) and keeps them in the engine; their fds are used later to fsync new file names.
- `open_folder(path, keep, next)`: opens one directory; `keep` stores it in the engine; then `next`. Failure gives `Error::Io`.
- `list()`: a plain blocking call (the ring cannot list a folder). `list_files` collects segments and logs. It checks for `snapshot`: something that is not a regular file there is `Error::Corrupt`, the store would look empty without it. It deletes a leftover `snapshot.tmp` (a half written snapshot that was never renamed), then goes to `open_segments(0)`. If listing had an error, `Error::Io`.
- `open_segments(index)`: for each segment, open read+write (`no_follow`), build a `Segment` with the file size, add it to `segments_`, raise `next_segment_` past its id. Segments are opened BEFORE records because records count live bytes in them. At the end, `read_snapshot`.
- `read_snapshot()`: no snapshot goes to `read_logs(0)`. Otherwise reads the whole file and calls `Engine::decode_snapshot` under the lock. If it fails: `Error::Corrupt` (a snapshot is renamed into place only after it is on disk, so a bad one means a bad disk).
- `read_logs(index)`: for each log in order, read it whole, build a `LogFile`, then under the lock call `Engine::replay`, push it to `logs_`, raise `next_log_`. A log with a record that no store wrote stops the open with `Error::Corrupt`. Then `repair` for this log, so only one log is in memory at a time. Replay stops at a torn record, but the file is never written again; new records go to a new log.
- `repair(index, log_index)`: for each `Repair` the replay of this log found, rewrite the chunk bytes at their place (an inline chunk may be missing from the segment after a power cut). If the segment no longer exists (compaction removed it) the repair is skipped; a later record points the object to its copy. It grows `size` of the segment if the write passes it and remembers the segment in `repaired`. Writing the same bytes again is harmless. Then the next log.
- `sync_repaired()`: fsyncs each repaired segment one at a time. Then `start_log`.
- `start_log()`: raises `changes_floor_` to at least `snapshot_sequence_` (changes before a snapshot are not known), calls `Engine::open_log` to make a fresh log, and answers the user callback with the engine. Failure: `Error::Io`.
- `read_whole(path, next)`: opens a file (`no_follow`), reads all of it into a string and hands over both; a short read is `Error::Io`.

#### `Engine::open(loop, options, callback)` (static)
Validates: `path` must not be empty, `chunk_size` not zero and at most 1 GiB, and `segment_size >= chunk_size + kChunkHeader` (a chunk must fit in a segment); otherwise `Error::InvalidName`. Strips trailing slashes (keeps a lone "/"). Creates the `OpenTask` and the `Engine` (which starts its two threads) and starts `make_folders`. Called by `Store::open` only. Note: `open_log` always creates a NEW log, and `current_` segment is created lazily at the first `allocate`.

### `src/store.cpp` — the public `Store` class

Every method converts `string_view` to `std::string` and forwards to `Engine` with the same name. No logic of its own, except `put_bytes` and `open`.

#### `kura::describe(Error)`
Returns a short text: "not found", "bucket not found", "bucket exists", "bucket not empty", "invalid name", "invalid range", "too large", "upload not found", "invalid part", "too old", "corrupt", "io", "finished", "busy", "no space", "too many"; "unknown" for any other value. For logs.

#### `Store::Store(engine)` and `Store::~Store()`
Private constructor holds the engine; the destructor calls `Engine::close`, a snapshot that is running stops and its callback does not come. The engine itself goes when the last writer that still holds it is done.

#### `Store::open`
Calls `Engine::open`; on error passes it; on success builds the `Store` with `new Store(...)` (the constructor is private so `make_shared` cannot be used) and calls back.

#### `Store::create_bucket`, `drop_bucket`, `buckets`
Forward. Name rules (3-63 small letters, digits, dots, dashes) are checked in `engine.cpp` (`valid_bucket`).

#### `Store::put`
Forward; returns a writer or error (`InvalidName`, `BucketNotFound`).

#### `Store::put_bytes(loop, bucket, key, bytes, options, callback)`
Convenience for data already in memory. Calls `put`, wraps the writer and the bytes in `shared_ptr` so they live in the callbacks, calls `write` once and then `finish`, then gives the `ObjectInfo` or the first error. Example: `store.put_bytes(loop, "avatars", "u1.png", png, {}, cb)`.

#### `Store::get`, `head`, `remove`, `list`
Forward. `get` and `head` and `list` are `const` and answer at once (memory only); `remove` is a log commit.

#### `Store::begin_upload`, `put_part`, `complete_upload`, `abort_upload`
Forward (multipart upload), like `find_upload` and `uploads`. The `upload` argument is the id string given by `begin_upload`.

#### `Store::changes`, `compact`, `snapshot`, `stats`
Forward.

## Settings, constants and limits

| Name | Value | Meaning |
|---|---|---|
| `kChunkHeader` | 12 | magic + length + crc32c before each chunk |
| `kChunkMagic` | 0x3148484b | marks a chunk header (chunk.cpp) |
| `kBlockSize` | 16 KiB | piece of a chunk above `kInlineLimit` with its own checksum |
| `kInlineLimit` | 64 KiB | biggest one-chunk object that rides in its log record |
| `kInlineWeight` | 16 | inline bytes count 1/16 toward the snapshot trigger |
| `Options::chunk_size` | 1 MiB default | size of a chunk, the most memory of an open writer |
| `Options::segment_size` | 1 GiB default | max size of a segment file |
| `Options::max_object_size` | 64 GiB default | writer gives `TooLarge` above this |
| `Options::snapshot_after` | 64 MiB default | log bytes before a snapshot |
| `Options::kept_changes` | 100000 default | history kept for replicas |
| `Options::sync` | true | only tests turn it off |
| `log_tries` (engine.hpp) | 60 | failed tries of a log write before its caller hears of it |
| `kLogRetryEvery` (engine.cpp) | 1 s | wait between retries |
| segment file name | 8 hex digits + `.seg` | in `data/` |
| log file name | 16 hex digits + `.log` | in `log/` |
| worker loop entries | 64 | ring size of the loops of the store's own threads |

## Things that bite

- Writers, readers: one call at a time. A second call while one runs gives `Error::Busy`. After `finish` any call gives `Error::Finished`.
- Dropping a writer or reader sets `dropped`; no callback ever arrives. Do not wait for one. Keep bytes passed to `write` and buffers passed to `read` alive until the callback.
- A writer and a reader belong to the loop they were made with; use them only on that loop's thread.
- After the first failed chunk write the writer is `finished`; start a new one.
- Order on finish: chunks fsync first, then the log record. Inline objects skip the first step by carrying the bytes in the record.
- Log write failure: tried again every second. After 60 tries the caller gets `NoSpace`; without room the tries go on and the store works again once there is some. A failure of another kind sets `broken_`, and every later commit gives `Error::Io` until reopen. A failed fsync also sets `broken_`.
- `RecordType` numbers and the chunk magic are on-disk formats. Changing them breaks old stores.
- Old log files are never written again; a torn tail stays and replay stops there every time. The next open still works because new records go to a new log.
- After an open that found unread records the store works on, but doesn't compact until it is opened again. Look at `stats().unread_records` after the open and tell somebody. A `.log.broken` file stays until a person removes it.
- Opening needs the segments opened BEFORE the snapshot and the logs are read (they count live bytes).
- `Engine` starts two threads. The last owner can be a function on one of them, hence the detach case in `~Worker`.
- A loop has to live until its callbacks came: the fsyncs and the snapshots answer it from the threads of the store.
- `Store` cannot be made with `make_shared` (private constructor).
- A snapshot that fails to decode stops opening with `Corrupt`; it is not skipped.
- `put_bytes` moves the bytes; do not use them after the call.
- A moved-from `ObjectWriter` or `ObjectReader` has a null core (unclear: not guarded).

## How to change it

1. **Add a new public Store function.** Declare it in `include/kura/store.hpp` (class `Store`), implement the real logic in `Engine` (declare in `src/engine.hpp`, body in `src/engine.cpp`), then add a one-line forwarder in `src/store.cpp` using the same pattern (convert `string_view` to `string`, `std::move` the callback). If it changes data, go through `Engine::commit`.
2. **Add a new error.** Add a value at the END of `enum class Error` in `store.hpp`, and add a case in `kura::describe` in `src/store.cpp` (otherwise it prints "unknown").
3. **Add a new log record type.** Add a value to `RecordType` in `engine.hpp` with a NEW number (never reuse), handle it in `Engine::apply` in `engine.cpp` (replay uses it), and add it to the snapshot encoding only if the state needs it. Old stores must still open.
4. **Change the chunk size rules.** `Options` defaults are in `store.hpp`; the checks in `Engine::open` (`open.cpp`) must still hold: `segment_size >= chunk_size + kChunkHeader`.
5. **Add a new step to opening.** Add a method to `OpenTask` in `open.cpp` and call it from the step before it (for example from `start_log` or `sync_repaired`). Call `fail(...)` on errors and take `engine->mutex_` when touching engine state.
