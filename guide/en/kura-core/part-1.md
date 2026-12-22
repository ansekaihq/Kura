# kura-core — part 1: build file, public header, checksums, encoding and the engine

## What this part is

Kura is the object store of the Ansekai project. Ansekai is the game backend platform. Kura keeps files ("objects") on one disk. Objects live in "buckets", like folders at the top level (the S3 idea). Kura is a C++23 static library. It runs its disk work on a Tsunagi `Loop`. Tsunagi is the io_uring based network and file engine that Ansekai is built on. A `Loop` is one thread that runs callbacks and io_uring operations. Kura never blocks a loop: every disk call takes a callback.

This part has seven files. `CMakeLists.txt` builds the library. `include/kura/kura.hpp` and `include/kura/store.hpp` are the public API that other projects use (Ansekai's `storage.cpp`, `routes.cpp` and `core/disk.hpp` include it). `src/checksum.*` has CRC-32C and SHA-256. `src/encoding.hpp` writes numbers and text as bytes in a fixed layout. `src/engine.cpp` (with its header `src/engine.hpp`) is the heart: the in-memory index, the write-ahead log, the snapshot, the fsync batching, segment allocation, compaction and upload bookkeeping. The writer and reader classes (`WriterCore::write`, `finish`, `flush`, `ReaderCore::read`) live in `src/io.cpp`. `Engine::open` lives in `src/open.cpp`. `Store` and `describe` live in `src/store.cpp`. Those are part 2 of this module. This guide still names them where the engine calls them.

The storage model in one paragraph. Object bytes are cut into "chunks". Each chunk is written into a big append-only file called a "segment" (`data/00000001.seg`). A chunk has a 12 byte header (magic, length, CRC) then the bytes. The facts about objects (names, sizes, where the chunks are) are in memory in maps. Every change is also appended as a "record" to a "log" file (`log/0000000000000001.log`). After a crash the log is replayed to rebuild memory. When the log grows big, a "snapshot" file holds all of memory at once, and old logs are deleted. A "sequence" is a counter that grows by one on every change. Replicas (other nodes that copy the store) ask `changes(after)` to follow the history.

## How it works from start to finish

A normal put of a small object:

```
caller thread (a Tsunagi loop)
  Store::put -> Engine::put           makes a WriterCore (no disk yet)
  ObjectWriter::write(bytes)          (io.cpp) fills a chunk in memory, hashes with Sha256
  ObjectWriter::finish                (io.cpp) flush():
       Engine::allocate               room in the current segment (or open_segment)
       write chunk to segment file    Engine::mark_written -> generation number
       Engine::commit_put             builds the payload with encode_object
            Engine::commit            lock: check -> ++sequence -> apply -> frame record
            Engine::write_log         write record to the log file at its place
            Engine::logged            ok / retry later / broken
            Engine::request_log_sync  wait for one shared fsync of the log
            sync thread: run_log_sync -> sync_all -> finish_sync -> waiters answered
       callback(ObjectInfo)
       Engine::maybe_snapshot         if the log grew enough
```

Big objects (more than one chunk, or bigger than `kInlineLimit`) write their chunks to the segment first, wait for `sync_data` (fsync of segment files), and only then commit the record. A small object of one chunk (at most `kInlineLimit`, and not a multipart part) also puts its chunk inside the log record (`PutInline`), so one fsync of the log is enough.

The rule that keeps it safe: nothing is visible and no callback fires until the record is on the disk. Memory is changed under the engine mutex at the same time as the sequence number is taken, so the log order equals the memory order.

Start up (in `open.cpp`, part 2): read `snapshot` with `decode_snapshot`, then `replay` each log file in order, which calls `apply` for each record. `apply` is the one function that changes memory for both live commits and replays.

Compaction:

```
Engine::compact -> choose()      pick segments with little live data
  CompactTask::copy(i)           read each live chunk, allocate room, write copy
  CompactTask::point()           sync_data, then one Relocate record (via commit)
  CompactTask::drop()            erase segments that nothing uses
  CompactTask::remove(...)       unlink files, then fsync the data folder
```

## Files

### `CMakeLists.txt` — builds the `kura` static library

It needs CMake 3.25. It sets `CMAKE_EXPORT_COMPILE_COMMANDS` so tools can read compile commands.

#### `TSUNAGI_DIR` (cache variable)
Path of the Tsunagi source. Default is `../Tsunagi` next to the Kura folder. If a parent project already defined the `tsunagi` target, Kura does not add it again (`if(NOT TARGET tsunagi)`).

#### `KURA_SANITIZE` (option, default OFF)
When ON it forces `TSUNAGI_SANITIZE`, and adds `-fsanitize=address,undefined -fno-omit-frame-pointer` to compile and link options. Use for tests that hunt memory bugs.

#### Library target `kura`
Sources are found by `file(GLOB_RECURSE ... src/*.cpp)` with `CONFIGURE_DEPENDS`, so a new `.cpp` in `src/` is picked up on the next build without editing this file. It is a STATIC library. It needs `cxx_std_23` (public, so users also get C++23). Public include folder is `include`. It links `tsunagi` publicly and `OpenSSL::Crypto` privately (SHA-256 comes from OpenSSL). Compile flags `-Wall -Wextra` are private.

#### Top-level-only block
`if(PROJECT_IS_TOP_LEVEL)` enables tests (`add_subdirectory(tests)`) and builds `store_bench` from `benchmarks/store_bench.cpp`. The benchmark measures a real disk and nothing runs it automatically. When Kura is a subproject (as inside Ansekai) none of this is built.

### `include/kura/kura.hpp` — umbrella header

Only `#include "kura/store.hpp"`. Users can include either one.

### `include/kura/store.hpp` — the public API

All types are in `namespace kura`. Internals (`detail::Engine`, `detail::WriterCore`, `detail::ReaderCore`) are only forward declared, so this header stays light. `tsunagi::Loop` is forward declared too.

#### `enum class Error`
The error values. Meanings:
- `NotFound`: the object key is not in the bucket.
- `BucketNotFound`: the bucket does not exist.
- `BucketExists`: creating a bucket that already exists.
- `BucketNotEmpty`: dropping a bucket that still has objects.
- `InvalidName`: bad bucket name, bad key, or metadata too big.
- `InvalidRange`: a read range outside the object.
- `TooLarge`: object bigger than `max_object_size` (raised in the writer, part 2).
- `UploadNotFound`: unknown multipart upload id.
- `InvalidPart`: part number 0, missing part, repeated part, or an empty part list.
- `TooOld`: `changes()` was asked for history that was already dropped. A replica must copy everything again.
- `Corrupt`: bytes on disk do not match their checksum (or a segment is missing).
- `Io`: a disk operation failed, or the store is broken.
- `Finished`: the writer was already used up.
- `Busy`: the last call of this writer/reader, or a compaction/snapshot, is still running.

#### `Callback<Value>` and `DoneCallback`
`Callback<Value>` is `std::function<void(std::expected<Value, Error>)>`. Every async call answers with a value or an `Error`. `DoneCallback` is the same with no value. Callbacks run on the loop that was passed to the call.

#### `describe(Error)`
Declared here, defined in `store.cpp`. Gives a short name for logs.

#### `struct Options`
Settings for `Store::open`:
- `path`: folder only this store uses.
- `chunk_size` (default 1 MiB): memory held for every open writer, and the size of one chunk.
- `segment_size` (default 1 GiB): when the current segment cannot hold the next chunk, a new one opens.
- `max_object_size` (default 64 GiB).
- `snapshot_after` (default 64 MiB): log bytes before a snapshot replaces the log.
- `kept_changes` (default 100000): how many changes are kept for replicas.
- `sync` (default true): only tests turn this off. Off means a crash can lose acknowledged writes.

#### `struct PutOptions`
`content_type` (default `application/octet-stream`) and a `metadata` map of string pairs. The total size of type plus all names and values may be at most 2048 bytes (checked by `valid_options`).

#### `struct ObjectInfo`
What is known about an object: `bucket`, `key`, `size`, `etag` (SHA-256 hex of the bytes; for a multipart object it is the hex of the hash of the part hashes, a dash, and the part count), `content_type`, `metadata`, `created_ms` (unix milliseconds), `sequence` (the change that wrote it, only grows).

#### `struct Range`
`offset` and `length`, for partial reads.

#### `struct ListPage`
`objects` and `next`. If `next` has a value, pass it as `after` to get the next page.

#### `enum class ChangeKind`
`CreateBucket`, `DropBucket`, `Put`, `Delete`.

#### `struct Change`
One history step: `sequence`, `kind`, `bucket`, `key`. For bucket changes the key is empty. A replica replays these in order and uses `get()` to fetch the bytes of a put.

#### `struct CompactResult`
`segments` removed and `freed_bytes`.

#### `struct Stats`
`buckets`, `objects`, `bytes` (what objects hold), `disk_bytes` (what segments take, compaction brings it closer to `bytes`), `segments`, `uploads`, `sequence`. For an admin panel.

#### `class ObjectWriter`
Takes the bytes of an object in pieces. Nothing is visible until `finish()`. It belongs to the loop it was made for, callbacks run on that loop, and only one call may run at a time (else `Error::Busy`). If dropped, it stops, no callback comes, and its bytes become garbage that compaction takes back.
- Move constructor and move assignment, destructor: defined in `io.cpp`.
- `write(bytes, callback)`: add bytes. They must stay alive until the callback.
- `finish(callback)`: make the object visible. The callback comes when it is on the disk and gives `ObjectInfo`.
- Private constructor takes a `shared_ptr<WriterCore>`. Only `detail::Engine` (friend) can make one.

#### `class ObjectReader`
Gives bytes in pieces. It keeps working even if the object is deleted meanwhile (it holds shared pointers to the segments).
- Move operations and destructor (in `io.cpp`).
- `info()`: the `ObjectInfo` taken when `get` was called.
- `remaining()`: bytes still to come.
- `read(buffer, callback)`: fill the buffer. The callback gives the byte count, zero means the end. The buffer must stay alive until the callback.

#### `class Store`
The object store. Every function can be called from any thread, with the loop of that thread. Callbacks run on that loop. It only holds a `shared_ptr<detail::Engine>`; the copy constructor and assignment are deleted.
- `static open(loop, options, callback)`: open the folder. The callback gets a `std::shared_ptr<Store>`. The constructor is private; the destructor and the deleted copy are declared. Bad options (empty `path`, `chunk_size` 0, or `segment_size` smaller than `chunk_size` plus 12) give `Error::InvalidName` (checked in `Engine::open`). A store that crashed comes back to its last finished write.
- `create_bucket(loop, name, callback)`: names use 3 to 63 small letters, digits, dots and dashes.
- `drop_bucket(loop, name, callback)`: only when the bucket has no objects.
- `buckets()`: the names, synchronous.
- `put(loop, bucket, key, options)`: returns an `ObjectWriter` or an error. Keys are 1 to 1024 bytes.
- `put_bytes(loop, bucket, key, bytes, options, callback)`: write an object that is already in memory.
- `get(loop, bucket, key, range)`: returns an `ObjectReader`. `range` is optional (default none = whole object). This method is `const`.
- `head(bucket, key)`: `ObjectInfo`, synchronous.
- `remove(loop, bucket, key, callback)`: delete an object.
- `list(bucket, prefix, after, limit)`: objects whose key starts with `prefix`, in key order, default limit 1000.
- `begin_upload(loop, bucket, key, options, callback)`: start a multipart upload, gives an upload id.
- `put_part(loop, upload, number)`: an `ObjectWriter` for one part (a part is never stored inline in the log). Writing the same number again replaces the old part.
- `complete_upload(loop, upload, parts, callback)`: join the parts in the given order, no byte is copied.
- `abort_upload(loop, upload, callback)`: forget the upload and its parts.
- `changes(after, limit)`: the changes after a sequence, for replicas. Default `limit` is 1000.
- `compact(loop, live_below, callback)`: rewrite segments that are mostly garbage. `live_below` is a fraction, for example 0.5.
- `snapshot(loop, callback)`: replace the log with a snapshot.
- `stats()`: numbers for a panel.

### `src/checksum.hpp` — checksum declarations

Namespace `kura::detail`. It forward declares the OpenSSL type `evp_md_ctx_st` so OpenSSL headers stay out of this header.

#### `crc32c(bytes, crc = 0)`
CRC-32C (Castagnoli). Every chunk and every log record and the snapshot carries one, so a flipped bit is found on read. Pass the previous result as `crc` to continue over more bytes.

#### `class Sha256`
SHA-256 in pieces. It names the content of an object (the etag). Moveable, not copyable (copy is not declared, so it is implicitly deleted by the user-declared move).
- `update(bytes)`, `finish()` returns 32 bytes. Do not use it after `finish()`.

#### `to_hex(bytes, size)`
Lowercase hex text.

### `src/checksum.cpp` — implementations

Includes OpenSSL `evp.h`, and `nmmintrin.h` on x86-64 only.

#### `kCastagnoli` (constant)
`0x82f63b78`, the reflected CRC-32C polynomial.

#### `make_tables()` (private, constexpr)
Builds 8 lookup tables of 256 entries at compile time. Table 0 is the classic byte table. Tables 1 to 7 are derived so that one loop step can process 8 bytes at once ("slicing by 8").

#### `kTables`
The result of `make_tables()`, computed at compile time.

#### `crc32c_tables(bytes, crc)` (private)
The portable software version. Inverts the crc, eats 8 bytes at a time (via `memcpy`, so no alignment problem), then the tail byte by byte, and inverts again. Used when the CPU has no SSE4.2 or when not on x86-64.

#### `crc32c_hardware(bytes, crc)` (private, x86-64)
Marked `target("sse4.2")`. Uses `_mm_crc32_u64` for 8 bytes and `_mm_crc32_u8` for the tail. Several times faster than the tables. Same result as the table version.

#### `kura::detail::crc32c`
The public function. On x86-64 it checks `__builtin_cpu_supports("sse4.2")` once (a function-local static) and picks hardware or tables. Callers: `engine.cpp` (`frame`, `encode_snapshot`, `decode_snapshot`, `replay`, `CompactTask::copy`) and `io.cpp` (chunk write and read).

#### `Sha256::Sha256()`
Creates an OpenSSL `EVP_MD_CTX` and starts SHA-256. If that fails it throws `std::bad_alloc`.

#### `Sha256::~Sha256()`
`EVP_MD_CTX_free`. Freeing nullptr (after a move) is fine.

#### Move constructor
Takes the context and leaves the other with nullptr (`std::exchange`).

#### Move assignment
Swaps the contexts. The old one is freed when the moved-from object dies.

#### `Sha256::update`
`EVP_DigestUpdate`. The return value is ignored (unclear: errors are not reported).

#### `Sha256::finish`
`EVP_DigestFinal_ex` into a 32 byte array and returns it. Return value ignored.

#### `to_hex`
Reserves `size * 2`, then writes two lowercase hex digits per byte. Used for `random_id` (upload ids), etags and part etags.

### `src/encoding.hpp` — bytes in a fixed layout

All numbers are little endian, so the same file opens on any machine. Header-only.

#### `class Encoder`
Appends to an internal `std::string`.
- `u8`, `u32`, `u64`: append the number, low byte first.
- `text(value)`: a `u32` length, then the bytes. No terminator.
- `bytes()`: reference to the string. Callers append raw bytes to it or `std::move` it out (this is done a lot in `engine.cpp`).

Example: `text("ab")` gives bytes `02 00 00 00 61 62`.

#### `class Decoder`
Reads what the Encoder wrote from a `string_view` (the view must outlive the Decoder). It never reads past the end. On a short or broken buffer it sets `ok()` to false and every later read returns zero or an empty string.
- `u8`, `u32`, `u64`: read one number.
- `text()`: reads a length, checks that many bytes are left, and returns a copy. A huge length makes `ok()` false instead of allocating.
- `ok()`: false after any failure.
- `done()`: true when all bytes were consumed (used by `decode_snapshot` to be strict).
- `take(size, fallback)` (private): the shared reader for the number functions.

### `src/engine.hpp` — engine types (read together with `engine.cpp`)

This is not in the file list of this chunk by name but it is the contract of `engine.cpp`, so its pieces are described here. All in `kura::detail`.

#### `failing_syncs` (inline atomic int)
Tests set it so that that many fsyncs of files report failure, like a disk that lost pages. The store itself never sets it. Read in `sync_all`.

#### `kChunkHeader` (12), `kInlineLimit` (64 KiB), `kInlineWeight` (16)
See the constants table.

#### `Location`
Where a chunk is: `segment` id, `offset` (points past the header), `length`, `crc`. Has `operator==`.

#### `Object`, `Part`, `Upload`
`Object` is `ObjectInfo` plus its chunk list. `Part` is `size`, a 32 byte SHA-256 `hash` and chunks. `Upload` is bucket, key, options and a map of number to `Part`.

#### `Segment`
A segment file: `id`, `path`, `file`, `size` (bytes given out), `live` (bytes that objects and parts still use), `upload_refs` (chunks of parts, compaction leaves such a segment alone), `leases` (writers that wrote here and did not finish). The engine mutex guards the numbers.

#### `Lease`
A guard held by a writer. While it exists, its segment cannot be compacted. The destructor calls `Engine::release`.

#### `LogFile`
A log file: `first` (its number), `path`, `file`, `size`, `last_sequence`. A snapshot that covers its last sequence makes it garbage.

#### `LogWrite`
A record on its way to the log: file wrapper, record bytes, log, `file_offset`, `start`/`end` (virtual positions), loop, callback, `tries`, retry `timer`.

#### `Allocation`
Result of `allocate`: the segment, the `offset` of the header, and a `Lease`.

#### `SyncWaiter` and `SyncState`
`SyncWaiter` is a loop, the position or generation it needs, and a callback. `SyncState` has `durable` (everything up to here is on disk), `running` and the waiters. There are two states: `log_sync_` and `data_sync_`.

#### `enum class RecordType`
`CreateBucket=1`, `DropBucket=2`, `Put=3`, `Delete=4`, `BeginUpload=5`, `PutPart=6`, `AbortUpload=7`, `CompleteUpload=8`, `Relocate=9`, `PutInline=10`. These numbers are on disk. Never renumber.

#### `Repair`
A chunk found in a log by a replay: segment, header offset, and header+payload bytes. The open step writes these back first, because the segment may have lost them in a power cut.

#### `Relocation`
Declared in the header and named in a `using` line of `engine.cpp`, but never used anywhere. `CompactTask::Move` does the same job.

#### `WriterCore` and `ReaderCore`
The shared state behind `ObjectWriter` and `ObjectReader`. Their methods (`write`, `finish`, `flush`, `read`) are defined in `io.cpp` (part 2). Fields: `dropped`, `busy`, `finished`, the pending `chunk`, the `inline_chunk`, collected `chunks` and `leases`, a running `Sha256`, `size`, and `generation` for the writer. For the reader: `info`, `chunks`, `starts`, `segments`, `position`, `end`, and a one chunk `cache`.

#### `Engine` class
Inherits `enable_shared_from_this`. Public API mirrors `Store`, plus helpers for writers (`allocate`, `mark_written`, `sync_data`, `commit_put`, `commit_part`, `release`). Private: `commit`, `write_log`, `logged`, `apply`, `count_chunks`, `put_object`, `remember`, `request_log_sync`, `run_data_sync`, `run_log_sync`, `finish_sync`, `open_segment`, `open_log`, `encode_snapshot`, `decode_snapshot`, `replay`, `maybe_snapshot`, `choose`. Friends `OpenTask` (in `open.cpp`) and `CompactTask`.

### `src/engine.cpp` — the engine

#### Constants at the top
`kSnapshotMagic`, `kSnapshotVersion`, `kRecordHeader`, `kRecordPrefix`, `kMaxKeySize`, `kMaxMetadataSize`, `kLogTries`, `kLogRetryEvery`, `kChunkMagic`. See the table. Note `kChunkMagic` is also defined in `io.cpp`. Both must stay equal.

#### Anonymous namespace helpers

##### `fail(error)`
Returns `std::unexpected(error)`. A short way to write error returns.

##### `now_ms()`
Unix time in milliseconds from `system_clock`. Used for `created_ms` of multipart objects.

##### `hex_name(number, digits, suffix)`
Formats a number as zero padded lowercase hex plus a suffix, with `snprintf`. Segment files use 8 digits and `.seg`. Log files use 16 digits and `.log`. Example: segment 26 is `0000001a.seg`.

##### `valid_bucket(name)`
3 to 63 characters, only `a-z`, `0-9`, `.` and `-`, and it must not start or end with `.` or `-`. Called by `create_bucket`.

##### `valid_key(key)`
Not empty, at most 1024 bytes, no NUL byte.

##### `valid_options(options)`
The content type size plus all metadata names and values must be at most 2048 bytes.

##### `encode_options(out, options)` / `decode_options(in)`
Write or read the content type, a count, and name/value pairs. The decoder stops early if the buffer ends.

##### `encode_chunks(out, chunks)` / `decode_chunks(in)`
A `u32` count, then per chunk: segment `u32`, offset `u64`, length `u32`, crc `u32`.

##### `encode_object(out, object)` / `decode_object(in)`
Bucket, key, size, etag, options (type and metadata), `created_ms`, chunks. The sequence is not included, the record carries it (the snapshot adds it by hand after each object).

##### `encode_part(out, part)` / `decode_part(in)`
Size, the 32 byte hash as text, chunks. If the stored hash is not 32 bytes the hash stays zero.

##### `frame(type, sequence, payload)`
Builds a log record: `u32` length of body, `u32` CRC-32C of body, then body = type byte + `u64` sequence + payload. A torn (half written) record fails the CRC and the replay stops there.

##### `random_id()`
16 random bytes from `std::random_device`, as 32 hex characters. Used as the upload id.

##### `sync_all(loop, fds, done)`
Fsyncs a list of file descriptors (`std::vector<int>`) on a loop and calls `done(true/false)` once when all finished. It makes a shared `Round` that owns temporary `File` wrappers (not owning the fd: the `false` argument) so they live until their callbacks ran. It also reads `failing_syncs` so tests can inject failures. An empty list calls `done(true)` at once.

##### `sync_folder(loop, folder, done)`
Takes an already open `File` of the folder (not a path), wraps its fd in a non-owning `File` and calls `sync(callback, false)`. The `false` is the `data_only` flag of Tsunagi's `File::sync` (default `true`), so this asks for a full sync, not only the data. Calls `done(true/false)`. Needed so a new or removed file name survives a crash. Callers: `open_segment` (data folder), `open_log` (log folder), `snapshot` (root folder), `CompactTask::remove` (data folder).

#### `kura::detail::run_on(target, current, function)`
If target is the current loop, call at once. Else `target->post(function)`. Used to deliver callbacks on the loop the caller gave.

#### `Lease::~Lease()`
Calls `engine->release(*segment)`.

#### `Engine::Engine(options)`
Stores options and starts the sync thread. The thread makes its own `Loop` (64 entries) and an hourly no-op `Timer`, because a posted job does not keep `run()` alive but a timer does. The constructor waits on a condition variable until the thread has published its loop pointer into `sync_loop_`. The notify happens under the lock so locals are not gone too early. Why a separate loop: the loop of a caller may stop when its work ends, and then waiters of other loops would never be answered.

#### `Engine::~Engine()`
Posts a `stop()` to the sync loop. If the destructor runs on the sync thread itself (the last owner was a callback of a sync round) it detaches, because a thread cannot join itself. Else it joins.

#### `Engine::options()`
Returns the options.

#### `Engine::release(segment)`
Locks and decrements `segment.leases`. Called from `Lease`'s destructor.

#### `Engine::count_chunks(chunks, sign, upload)`
Adjusts the `live` byte count of each chunk's segment by `sign * (length + kChunkHeader)`. With `upload` true it also changes `upload_refs`. When adding (`sign > 0`) it also raises `next_segment_` above every segment number seen, so a number named by the log is never reused for a new segment even if compaction removed the file. A chunk whose segment is unknown is skipped. Callers: `apply`, `put_object`, `decode_snapshot`.

#### `Engine::remember(kind, sequence, bucket, key)`
Appends to the `changes_` deque. If it has more than `kept_changes` entries, the oldest are dropped and `changes_floor_` becomes the sequence of the dropped one. `changes()` uses the floor to say `TooOld`.

#### `Engine::apply(type, sequence, payload)`
The only place that changes memory because of a record. Runs for live commits (under the lock) and for log replay. Per record type:
- `CreateBucket`: creates the empty bucket and remembers it.
- `DropBucket`: erases it and remembers it.
- `Put`: decodes the object and calls `put_object`.
- `PutInline`: same, but the record also holds the chunk bytes. While replaying, if the object has one chunk and the stored bytes have the right size, the bytes go into `repairs_` so open can write them back to the segment.
- `Delete`: if the bucket and key exist, subtract its chunks, erase, remember. Missing ones are silently ignored.
- `BeginUpload`: stores a new `Upload` under its id.
- `PutPart`: if the upload exists, subtract the old part with that number, add the new one (counted as upload refs), store it.
- `AbortUpload`: subtract all parts and erase the upload.
- `CompleteUpload`: reads id, the part numbers and the object. Ignored if the upload or bucket is missing, or if any named part is missing (a replay of a broken log). Otherwise appends all part chunks to the object chunks (no copy), subtracts the part refs, sets the sequence, subtracts the old object with that key if any, adds the new chunks, erases the upload, remembers a Put, and stores the object.
- `Relocate`: a list of moves made by compaction. For each: skip if the pair is not two locations, the bucket is gone, the object is gone, its sequence differs from the recorded version, the index is out of range or the current chunk is not the recorded "from". Otherwise subtract the old location, add the new one and swap it into the object.
Edge case: a decoder failure inside `apply` is not checked (unclear: a broken payload that passed the CRC would produce an object with empty fields).

#### `Engine::put_object(object, sequence)`
Stores an object in memory. If the bucket does not exist, it does nothing. Sets the sequence, gives back the old version's bytes (subtracts), adds the new chunks, remembers a Put and inserts.

#### `Engine::commit(loop, type, payload, check, after_apply, callback, inline_bytes)`
The core write path. Under one lock: refuse with `Io` if the store is `broken_`, `stalled_` (a log write is being retried) or has no log; else run `check()` (may refuse with a specific error). If allowed: take the next sequence, call `apply`, call `after_apply` (used to read the new `ObjectInfo` out of memory), build the framed record, reserve its place in the current log (`log->size`, `log_position_`), register it in `log_writes_` and add to `log_since_snapshot_` (inline bytes count `kInlineWeight` times less). Then, outside the lock (callbacks never run under the lock because they may call the engine again), it either answers the refusal or makes a `LogWrite` job and calls `write_log`. Note: memory is changed before the disk write, so a failure later marks the store broken.

#### `Engine::write_log(job)`
Writes the record at its fixed offset using a fresh `File` wrapper. The callback goes to `logged`. Holds a `shared_ptr` to the engine so it stays alive.

#### `Engine::logged(job, written)`
Handles the result of a log write. If it failed and `tries < kLogTries`: count one stall (first try only), increment tries, keep the job in `log_retries_`, and retry after `kLogRetryEvery` using a `Timer` on the job (weak pointers, so a dropped engine does nothing). The record goes to the same place again and later records stay unanswered, because a restart cannot read past a hole. If it succeeded or tries ran out: clear the stall, remove the write from `log_writes_`, update `log_written_` (the first position still in the air, or the end), mark the log file dirty. If it failed for good, `broken_ = true`. After that: a failure answers all log sync waiters with `Io` and calls the callback with `Io`; a success calls `request_log_sync` and then the callback, and `maybe_snapshot`.

#### `Engine::request_log_sync(loop, end, callback)`
Waits until the log is durable up to `end`. If `options_.sync` is false it answers at once. Under the lock: if already durable, answer; if broken, answer `Io` (after a failed fsync the next one can say yes for pages the kernel dropped, so nothing new is promised); else queue a waiter and, if no round is running, start one by posting `run_log_sync` to the sync loop. Many writes share one fsync this way.

#### `Engine::run_log_sync(loop)`
Under the lock, takes `log_written_` as the target and the list of dirty log files; clears the dirty set. Then `sync_all` them and finishes with `finish_sync`. Durable only up to the first record still in the air.

#### `Engine::sync_data(loop, generation, callback)`
Same idea for segment files: waits until generation `generation` is on disk. Answers at once if `sync` is off or `generation == 0`. Used by writers (before the log record), by `snapshot` and by compaction.

#### `Engine::run_data_sync(loop)`
Takes `written_generation_` as the target and the fds of all dirty segments (holding shared pointers so they live), clears the dirty set, `sync_all`, `finish_sync`.

#### `Engine::finish_sync(state, loop, reached, failed)`
Called when a sync round ends. If failed (or the store is already broken): set `broken_` and answer all waiters with `Io`. Else raise `durable` to `reached`, split the waiters into done and still waiting (`std::ranges::partition`). Then decide if another round is needed: yes if waiters remain and more was written than is durable. Waiters are answered outside the lock, each on its own loop with `run_on`. If another round is needed it starts at once.

#### `Engine::mark_written(segment)`
Writers call it after writing a chunk. Marks the segment dirty and returns the new `written_generation_` for `sync_data`.

#### `Engine::allocate(loop, bytes, callback)`
Gives room for `bytes` in the current segment: offset = current size, size grows, `leases++`, and a `Lease` is built in place (a temporary would release in its destructor). If it does not fit (or there is no segment), the request is parked in `room_waiters_` and `open_segment` starts (only once, guarded by `opening_segment_`); when the new segment exists, waiters retry `allocate`. If opening failed, they get `Io`. The callback runs outside the lock.

#### `Engine::open_segment(loop)`
Takes the next segment id, creates `data/<id>.seg` with `exclusive` (never reuses a file), fsyncs the data folder (the name must survive a crash before anything points into it), then registers it in `segments_` and makes it `current_`. Then wakes all waiters with true or false.

#### `Engine::open_log(loop, done)`
Same for a new log file in `log/`: next number, exclusive create, fsync log folder, then adds to `logs_` and makes it the current `log_`. Used by `snapshot` and (part 2) by open.

#### `Engine::create_bucket`
Validates the name (`InvalidName`), then `commit` a `CreateBucket` record with a check for `BucketExists`.

#### `Engine::drop_bucket`
`commit` a `DropBucket` record with a check: `BucketNotFound`, or `BucketNotEmpty`.

#### `Engine::buckets()`
Locks and lists bucket names.

#### `Engine::put(loop, bucket, key, options)`
Checks key and options (`InvalidName`) and that the bucket exists (`BucketNotFound`), then builds a `WriterCore` and returns an `ObjectWriter`. No disk work yet. The bucket is checked again at commit time.

#### `Engine::put_part(loop, upload, number)`
`InvalidPart` if the number is 0, `UploadNotFound` if unknown. Copies the upload's bucket and key into a `WriterCore` that has `upload` and `number` set (this is what marks it as a part writer).

#### `Engine::commit_put(loop, object, callback, inline_chunk)`
Encodes the object (and the chunk bytes if inline) and commits a `Put` or `PutInline` record. The check is that the bucket still exists. `after_apply` copies the stored `ObjectInfo` (with the real sequence) into a result. The callback gets that info or the error. Called by `WriterCore::finish`.

#### `Engine::commit_part(loop, upload, number, part, callback)`
Commits a `PutPart` record. The check is that the upload still exists. The callback gets an `ObjectInfo` with only `size` and `etag` (hex of the part hash).

#### `Engine::get(loop, bucket, key, range)`
Under the lock: finds the object, copies its info and chunk list, and for each chunk looks up the segment (a missing one gives `Corrupt`), recording the start offset of each chunk and holding a `shared_ptr` to each segment so that compaction or delete cannot pull the file away. Then checks the range: if `offset > size` or `length > size - offset` it is `InvalidRange` (written to avoid overflow). Sets `position` and `end`. Returns an `ObjectReader`.

#### `Engine::head(bucket, key)`
`BucketNotFound`, `NotFound`, or the info.

#### `Engine::remove(loop, bucket, key, callback)`
Commits a `Delete` record, check gives `BucketNotFound` or `NotFound`. The chunks only become garbage; compaction frees the disk.

#### `Engine::list(bucket, prefix, after, limit)`
Objects are in a sorted map. Start at `lower_bound(prefix)`, or `upper_bound(after)` when `after` is set (and if `after` is smaller than `prefix`, start from the prefix). Walk while keys start with the prefix. When the page is full and there is one more object, `next` is the last key of the page. Example: keys a1,a2,a3, limit 2: first page [a1,a2] next "a2"; second call with after "a2" gives [a3] and no next. Limit 0 is undefined behavior if any object matches: `page.objects.size() == limit` is true at once and `back()` runs on an empty vector. Neither `Engine::list` nor `Store::list` guards it.

#### `Engine::begin_upload(loop, bucket, key, options, callback)`
Validates key and options, makes a random id, commits a `BeginUpload` record (check: the bucket exists), and answers with the id.

#### `Engine::complete_upload(loop, upload_id, numbers, callback)`
First pass under the lock builds the object without committing: errors are `UploadNotFound`, `InvalidPart` (empty list, missing part, or a number repeated). It sums part sizes and feeds each part's 32 byte hash into a new `Sha256`. The etag is that hash in hex, a dash and the number of parts (like S3). It copies content type and metadata and sets `created_ms`. Then it commits a `CompleteUpload` record. Because the parts may change between the check and the commit, the commit checks again under its lock. The chunk list is not built here: `apply` joins the chunks of the parts. The etag is therefore not the hash of the whole bytes.

#### `Engine::abort_upload(loop, upload, callback)`
Commits `AbortUpload`; the check gives `UploadNotFound`.

#### `Engine::changes(after, limit)`
`TooOld` if `after < changes_floor_`. Else up to `limit` changes with sequence greater than `after`, in order.

#### `Engine::stats()`
Under the lock: counts buckets, uploads, segments, objects, sums object sizes (`bytes`) and segment sizes (`disk_bytes`). It walks every object, so it costs time in a big store.

#### `Engine::encode_snapshot()`
Writes all memory: magic, version, `sequence_`, `changes_floor_`, `next_segment_`, then for each bucket its name, object count and each object (with its sequence), then uploads with parts, then a CRC-32C at the end. The caller holds the lock.

#### `Engine::decode_snapshot(bytes)`
False if too short, if the CRC at the end does not match, or if magic/version differ. Restores `sequence_`, `snapshot_sequence_`, `changes_floor_` (at least `sequence_`, since the change list is not in the snapshot), `next_segment_` and all buckets, objects (counting chunks) and uploads. Returns true only if the decoder is `ok()` and `done()` (every byte consumed). Part of the engine may be half filled when it returns false (unclear: how open handles this is in `open.cpp`).

#### `Engine::replay(bytes, log)`
Walks a log file in memory. Each record: needs at least header+prefix bytes, a sane length, and a matching CRC, else it stops (a torn tail). Records at or below the current `sequence_` are skipped (the snapshot already has them) but still raise `log.last_sequence`. Others go through `apply` and set `sequence_`. `replaying_` is true during the loop so `apply` collects repairs.

#### `Engine::maybe_snapshot(loop)`
If no snapshot is running and `log_since_snapshot_ >= snapshot_after`, starts `snapshot` with an empty callback. Called after every successful log sync.

#### `Engine::snapshot(loop, callback)`
Refuses with `Io` when the store is broken (memory could hold changes the disk lost), `Busy` when another snapshot runs. Steps: 1) open a new log so every old log is covered; 2) under the lock encode the snapshot, remember the covered sequence and written generation, reset `log_since_snapshot_`; 3) `sync_data` (small objects may only be safe in a log so far); 4) write `snapshot.tmp`, fsync it; 5) rename it to `snapshot` (atomic swap); 6) fsync the root folder; 7) delete log files that are not the current one and have `last_sequence <= covered`; 8) clear the `snapshotting_` flag and answer. Any failure answers `Io` and clears the flag. Old log deletes are fire and forget.

#### `CompactTask` (struct, in `kura::detail`)
The state of one compaction. Holds the loop, engine, callback, candidate segments, a list of `Move` (bucket, key, object sequence, chunk index, `from` location, source segment, `to` location), leases for the new copies and the last written generation.
- `finish(result)`: clears `compacting_` and answers once.
- `copy(index)`: copies move number `index`. Reads the chunk bytes after a header gap and checks the length and CRC. A chunk that cannot be read or fails the CRC is left where it is (`to = from`), so a reader will see the same problem. Otherwise builds the header (`kChunkMagic`, length, crc), `allocate`s room, writes it, records `to`, keeps the lease, calls `mark_written`, then goes on. At the end of the list it calls `point()`. An allocate or write failure ends the whole task.
- `point()`: `sync_data` so the copies are on the disk before anything points to them. Counts moves that really moved. If none, goes to `drop()`. Else commits one `Relocate` record listing all moves, then `drop()`.
- `drop()`: releases the leases, then under the lock erases candidate segments with `live == 0`, `leases == 0`, `upload_refs == 0` and not the current one, summing `segments` and `freed_bytes`. Then `remove`.
- `remove(removed, index, result)`: unlinks files one by one (ignoring errors), then fsyncs the data folder and finishes with the result.

A reader that already holds a removed segment keeps reading, since it holds a `shared_ptr` to the open file.

#### `Engine::compact(loop, live_below, callback)`
Makes the task. Under the lock: `Busy` if one is running, `Io` if broken; else `choose` and set `compacting_`. Then `copy(0)`.

#### `Engine::choose(task, live_below)`
Caller holds the lock. A segment is a candidate if it is not current, not empty, has no leases and no upload refs, and `live < size * live_below`. Then every chunk of every object that lives in a candidate becomes a `Move`. Cost: it walks all objects.

## Settings, constants and limits

| Name | Value | Meaning |
|---|---|---|
| `Options::chunk_size` | 1 MiB | Memory per open writer, size of a chunk |
| `Options::segment_size` | 1 GiB | Max size of one segment file |
| `Options::max_object_size` | 64 GiB | Largest object |
| `Options::snapshot_after` | 64 MiB | Weighted log bytes before an automatic snapshot |
| `Options::kept_changes` | 100000 | Changes kept for replicas |
| `Options::sync` | true | fsync before answering; off only in tests |
| `kMaxKeySize` | 1024 | Longest key in bytes |
| `kMaxMetadataSize` | 2048 | Content type plus all metadata names and values |
| bucket name | 3 to 63 chars | `a-z 0-9 . -`, not starting or ending with `.` or `-` |
| `kChunkHeader` | 12 | Magic (4) + length (4) + CRC (4) before every chunk |
| `kChunkMagic` | `0x3148484b` ("KHH1" as little endian text) | Start marker of a chunk; also defined in `io.cpp` |
| `kInlineLimit` | 64 KiB | One chunk objects up to this also travel inside the log record |
| `kInlineWeight` | 16 | Inline bytes count this much less toward the snapshot trigger |
| `kRecordHeader` | 8 | Length and CRC of a log record |
| `kRecordPrefix` | 9 | Type (1) and sequence (8), covered by the CRC |
| `kSnapshotMagic` | `0x53484b4b` | Marks a snapshot file |
| `kSnapshotVersion` | 1 | Snapshot layout version |
| `kLogTries` | 60 | Extra tries of a failed log write |
| `kLogRetryEvery` | 1 second | Pause between those tries |
| `kCastagnoli` | `0x82f63b78` | CRC-32C polynomial (reflected) |
| sync loop entries | 64 | Size of the loop of the sync thread |
| sync thread timer | 1 hour | No-op timer that keeps the sync loop running |
| upload id | 32 hex chars | From 16 random bytes |
| files | `data/%08x.seg`, `log/%016x.log`, `snapshot`, `snapshot.tmp` | Layout of the store folder |

## Things that bite

- Never run a callback under the engine mutex. `commit`, `allocate`, `finish_sync` and others copy what they need, unlock, and only then call back. Keep that rule.
- `apply` is shared by live commits and replay. A change to `apply` changes how old logs are read. The record layouts and `RecordType` numbers are on disk and must not change; add a new type with the next number instead.
- Memory is changed before the log write finishes. A permanent log write failure sets `broken_`, and from then on all writes, snapshots and compactions fail with `Io`. Only reopening the store fixes it.
- A failed log write is retried in the same place and new commits are refused (`stalled_`) meanwhile. This is on purpose, a hole in the log would lose everything after it.
- After any failed fsync the store is marked broken, because the next fsync can succeed for pages the kernel dropped.
- Sync rounds run on the engine's own thread and loop. Waiters are answered on their own loops with `run_on`. The last owner of the engine can be that thread, so the destructor detaches in that case.
- `next_segment_` must never go down or reuse a number the log still names. `count_chunks` and the snapshot keep it safe.
- Compaction skips segments with `leases` or `upload_refs`. Part chunks stay where they are until the upload is completed or aborted.
- `CompleteUpload` does not copy bytes, so the object shares chunk locations with the parts. The multipart etag is not the SHA-256 of the whole content.
- `kChunkMagic` exists in both `engine.cpp` and `io.cpp`. Change both or neither.
- The `Decoder` views the buffer, it does not copy. Keep the buffer alive while decoding.
- `Sha256::update` and `finish` ignore OpenSSL errors.
- `Engine::list` with `limit` 0 is unsafe: `page.objects.back()` on an empty vector when any object matches. `Store::list` passes `limit` straight through, so callers must never pass 0.
- `stats()` and `choose()` walk all objects under the lock. Expect them to be slow on very large stores.
- `file(GLOB_RECURSE ...)` means new source files need no CMake edit, but a deleted file needs a reconfigure.

## How to change it

1. Add a new log record type (for example a "rename object"): add a value to `RecordType` in `src/engine.hpp` with the next number (11). Add a `case` in `Engine::apply` in `engine.cpp`. Write a public method (in `store.hpp`, `store.cpp`, `Engine` in `engine.hpp`) that builds the payload with `Encoder` and calls `commit` with a `check` lambda. If it changes what replicas see, call `remember`. If it touches chunks, keep `count_chunks` right. Add a test in `tests/store_test.cpp` and a crash test.
2. Add a new error: add it to `enum class Error` in `include/kura/store.hpp` and to `describe` in `src/store.cpp`. Return it with `fail(...)` from `engine.cpp`.
3. Add a new option: add the field to `Options` in `store.hpp` with a default, check it in `Engine::open` validation in `src/open.cpp` if it needs rules, then read it through `options_` in `engine.cpp`.
4. Change the snapshot layout: bump `kSnapshotVersion` and keep `decode_snapshot` able to read (or reject) the old version. Edit `encode_snapshot` and `decode_snapshot` together. Existing stores will fail to decode a new version, so decide how they migrate.
5. Change the compaction choice: edit `Engine::choose` (the segment filter and the `live_below` rule). The copy, point and drop steps in `CompactTask` do not need to change.
