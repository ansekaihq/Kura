# kura-core — part 1: build file, public header, checksums, encoding and the engine

## What this part is

Kura is the object store of the Ansekai project. Ansekai is the game backend platform. Kura keeps files ("objects") on one disk. Objects live in "buckets", like folders at the top level (the S3 idea). Kura is a C++23 static library. It runs its disk work on a Tsunagi `Loop`. Tsunagi is the io_uring based network and file engine that Ansekai is built on. A `Loop` is one thread that runs callbacks and io_uring operations. Kura never blocks a loop: every disk call takes a callback.

This part has eleven files. `CMakeLists.txt` builds the library. `include/kura/kura.hpp` and `include/kura/store.hpp` are the public API that other projects use (Ansekai's `storage.cpp`, `routes.cpp` and `core/disk.hpp` include it). `src/checksum.*` has CRC-32C and SHA-256. `src/encoding.hpp` writes numbers and text as bytes in a fixed layout. `src/engine.cpp` (with its header `src/engine.hpp`) is the heart: the in-memory index, the write-ahead log, the snapshot, the fsync batching, segment allocation, compaction and upload bookkeeping. The writer and reader classes (`WriterCore::write`, `finish`, `flush`, `ReaderCore::read`) live in `src/io.cpp`. `Engine::open` lives in `src/open.cpp`. `Store` and `describe` live in `src/store.cpp`. Those are part 2 of this module. This guide still names them where the engine calls them.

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
Engine::compact -> CompactTask::start -> choose()   pick segments with little live data, the emptiest first
  CompactTask::walk()            find the chunks in them, a few objects at a time (next_objects)
  for every segment:             next_candidate (does it fit on the disk) -> next_batch
    CompactTask::copy(i)         read each live chunk, allocate room, write copy
    CompactTask::point()         sync_data, then one Relocate record for the batch (via commit)
    CompactTask::drop()          wait for the log, then unlink the empty segment
  CompactTask::sync_names()      fsync the data folder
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
- `TooLarge`: object bigger than `max_object_size` (raised in the writer, part 2), or the parts of an upload together are.
- `UploadNotFound`: unknown multipart upload id.
- `InvalidPart`: part number 0 or above 10000, missing part, repeated part, an empty part list, or a part that was replaced while the upload was being completed.
- `TooOld`: `changes()` was asked for history that was already dropped. A replica must copy everything again.
- `Corrupt`: bytes on disk do not match their checksum, an object does not fit its chunks, or a segment is missing; also the answer of `compact` after an open that found unread records.
- `Io`: a disk operation failed, or the store is broken.
- `Finished`: the writer was already used up.
- `Busy`: the last call of this writer/reader, or a compaction/snapshot, is still running.
- `NoSpace`: the disk is nearly full (see `Options::keep_free`) or a write found no room. Reads and deletes still work.
- `TooMany`: `max_buckets` or `max_uploads` is reached.

#### `Callback<Value>` and `DoneCallback`
`Callback<Value>` is `std::function<void(std::expected<Value, Error>)>`. Every async call answers with a value or an `Error`. `DoneCallback` is the same with no value. Callbacks run on the loop that was passed to the call.

#### `describe(Error)`
Declared here, defined in `store.cpp`. Gives a short name for logs.

#### `struct Options`
Settings for `Store::open`:
- `path`: folder only this store uses.
- `chunk_size` (default 1 MiB, at most 1 GiB): the size of one chunk, and the most memory of an open writer.
- `segment_size` (default 1 GiB): when the current segment cannot hold the next chunk, a new one opens.
- `max_object_size` (default 64 GiB).
- `snapshot_after` (default 64 MiB): log bytes before a snapshot replaces the log.
- `kept_changes` (default 100000): how many changes are kept for replicas. Their names take 32 MiB at most, with long keys fewer are kept.
- `sync` (default true): only tests turn this off. Off means a crash can lose acknowledged writes.
- `keep_free` (default 64 MiB): the reserve. New objects leave this much of the disk free, on a small disk a twentieth of it. The log, snapshots and compaction may use it, see `Engine::has_room`.
- `max_buckets` (default 10000), `max_uploads` (default 10000): more give `TooMany`.
- `upload_lifetime` (default 7 days): an upload that got no part for so long is forgotten by the next compaction, or when `max_uploads` is reached. A start of the store counts as a part, the time is not on the disk.

#### `struct PutOptions`
`content_type` (default `application/octet-stream`) and a `metadata` map of string pairs. The total size of type plus all names and values may be at most 2048 bytes (checked by `valid_options`).

#### `struct ObjectInfo`
What is known about an object: `bucket`, `key`, `size`, `etag` (SHA-256 hex of the bytes; for a multipart object it is the hex of the hash of the part hashes, a dash, and the part count), `content_type`, `metadata`, `created_ms` (unix milliseconds), `sequence` (the change that wrote it, only grows).

#### `struct Range`
`offset` and `length`, for partial reads.

#### `struct ListPage`
`objects` and `next`. If `next` has a value, pass it as `after` to get the next page.

#### `struct UploadInfo`
An open upload: `id`, `bucket`, `key`, `parts` (how many) and `bytes` (what they hold). `find_upload` and `uploads` give it.

#### `enum class ChangeKind`
`CreateBucket`, `DropBucket`, `Put`, `Delete`.

#### `struct Change`
One history step: `sequence`, `kind`, `bucket`, `key`. For bucket changes the key is empty. A replica replays these in order and uses `get()` to fetch the bytes of a put.

#### `struct CompactResult`
`segments` removed and `freed_bytes`.

#### `struct Stats`
`buckets`, `objects`, `bytes` (what objects hold), `disk_bytes` (what segments take, compaction brings it closer to `bytes`), `segments`, `uploads`, `sequence`, `unread_records` (records the open couldn't read: whole ones behind a broken place of a log, and ones that are missing between two logs; their changes aren't in the store). For an admin panel. After a power cut unread records are writes nobody was told were kept. Without one the disk lost something, and a copy of the store is needed.

#### `class ObjectWriter`
Takes the bytes of an object in pieces. Nothing is visible until `finish()`. It belongs to the loop it was made for, callbacks run on that loop, and only one call may run at a time (else `Error::Busy`). If dropped, it stops, no callback comes, and its bytes become garbage that compaction takes back.
- Move constructor and move assignment, destructor: defined in `io.cpp`.
- `write(bytes, callback)`: add bytes. They must stay alive until the callback. Bytes that fit in memory are taken at once: the callback then runs before `write` returns.
- `finish(callback)`: make the object visible. The callback comes when it is on the disk and gives `ObjectInfo`.
- Private constructor takes a `shared_ptr<WriterCore>`. Only `detail::Engine` (friend) can make one.

#### `class ObjectReader`
Gives bytes in pieces. It keeps working even if the object is deleted meanwhile (it holds shared pointers to the segments).
- Move operations and destructor (in `io.cpp`).
- `info()`: the `ObjectInfo` taken when `get` was called.
- `remaining()`: bytes still to come.
- `read(buffer, callback)`: fill the buffer. The callback gives the byte count, zero means the end. The buffer must stay alive until the callback.

#### `class Store`
The object store. Every function can be called from any thread, with the loop of that thread. Callbacks run on that loop, so it has to live until they came. The destructor calls `Engine::close`: a snapshot that is running stops, its callback does not come, and a change that waits for room on the disk fails. The class only holds a `shared_ptr<detail::Engine>`; the copy constructor and assignment are deleted.
- `static open(loop, options, callback)`: open the folder. The callback gets a `std::shared_ptr<Store>`. The constructor is private; the destructor and the deleted copy are declared. Bad options (empty `path`, `chunk_size` 0, or `segment_size` smaller than `chunk_size` plus 12) give `Error::InvalidName` (checked in `Engine::open`). A store that crashed comes back to its last finished write.
- `create_bucket(loop, name, callback)`: names use 3 to 63 small letters, digits, dots and dashes.
- `drop_bucket(loop, name, callback)`: only when the bucket has no objects. Its open uploads are forgotten with it.
- `buckets()`: the names, synchronous.
- `put(loop, bucket, key, options)`: returns an `ObjectWriter` or an error. Keys are 1 to 1024 bytes.
- `put_bytes(loop, bucket, key, bytes, options, callback)`: write an object that is already in memory.
- `get(loop, bucket, key, range)`: returns an `ObjectReader`. `range` is optional (default none = whole object). This method is `const`.
- `head(bucket, key)`: `ObjectInfo`, synchronous.
- `remove(loop, bucket, key, callback)`: delete an object.
- `list(bucket, prefix, after, limit)`: objects whose key starts with `prefix`, in key order, default limit 1000. One page has 10000 at most. A limit of 0 gives an empty page without `next`.
- `begin_upload(loop, bucket, key, options, callback)`: start a multipart upload, gives an upload id.
- `find_upload(upload)`: what is known about an open upload, synchronous. The id alone gives the right to write to it, so a caller that takes ids from others asks here which bucket and key it belongs to.
- `uploads(bucket)`: the open uploads of a bucket, synchronous.
- `put_part(loop, upload, number)`: an `ObjectWriter` for one part (a part is never stored inline in the log). Numbers go from 1 to 10000. Writing the same number again replaces the old part. All parts together hold at most `max_object_size`.
- `complete_upload(loop, upload, parts, callback)`: join the parts in the given order, no byte is copied.
- `abort_upload(loop, upload, callback)`: forget the upload and its parts.
- `changes(after, limit)`: the changes after a sequence, for replicas. Default `limit` is 1000, one call gives 10000 at most: ask again after the last one until nothing comes.
- `compact(loop, live_below, callback)`: rewrite segments that are mostly garbage, one after the other. `live_below` is a fraction, for example 0.5. A segment whose copies do not fit on the disk is left alone; if that leaves nothing to do the answer is `NoSpace`. A store that found unread records answers `Corrupt` until it is opened again: the bytes they point to look like garbage and may still be needed.
- `snapshot(loop, callback)`: replace the log with a snapshot. It runs on a thread of the store, reads and writes go on meanwhile.
- `stats()`: numbers for a panel.

### `src/checksum.hpp` — checksum declarations

Namespace `kura::detail`. It forward declares the OpenSSL type `evp_md_ctx_st` so OpenSSL headers stay out of this header.

#### `crc32c(bytes, crc = 0)`
CRC-32C (Castagnoli). Every chunk and every log record and the snapshot carries one, so a flipped bit is found on read. Pass the previous result as `crc` to continue over more bytes.

#### `crc32c_join(first, second, second_size)`
The checksum of two pieces that lie behind each other, from the checksum of each. The snapshot needs it: its header holds a count that is known only after the rest was written.

#### `class CrcJoiner`
Joins the checksums of many pieces of one size with a few table lookups each. `CrcJoiner(size)` builds the tables, `join(first, second)` adds one more piece. `seal_chunk` uses it, so a chunk with block checksums needs one pass over its bytes and not two.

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
The public function. On x86-64 it checks `__builtin_cpu_supports("sse4.2")` once (a function-local static) and picks hardware or tables. Callers: `chunk.cpp` (`seal_chunk`, `decode_blocks`), `engine.cpp` (`frame`, `SnapshotTask`, `decode_snapshot`, `replay`) and `io.cpp` (reading).

#### `kura::detail::crc32c_join`
A CRC adds up: the first checksum is carried over as many zeros as the second piece has bytes, then the second one is added with xor. `crc32c` inverts its value at both ends, so the function inverts it back around the zeros.

#### `CrcJoiner::CrcJoiner(size)`, `CrcJoiner::join`
The way over the zeros is linear, so it is enough to know what becomes of each of the 32 bits. The constructor asks `crc32c_join` for each bit and fills 4 tables of 256 entries, `join` is 4 lookups.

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
- `view()`: the same without a copy, it points into the buffer. The replay uses it for the chunks of small objects.
- `ok()`: false after any failure.
- `done()`: true when all bytes were consumed (used by `decode_snapshot` to be strict).
- `take(size, fallback)` (private): the shared reader for the number functions.

### `src/chunk.hpp`, `src/chunk.cpp` — how a chunk lies in a segment

```
[magic u32][length u32][crc32c of the bytes u32][the bytes ...][only above 64 KiB: magic "KHHB" u32][crc32c of every 16 KiB block u32 ...][crc32c of this trailer u32]
```

#### `kChunkHeader` (12), `kInlineLimit` (64 KiB), `kBlockSize` (16 KiB)
Header size, the biggest object that rides in its log record, and the piece of a big chunk that has a checksum of its own.

#### `blocks_size(length)`
What the block checksums take behind a chunk of this length. Zero up to `kInlineLimit`: such a chunk is read whole.

#### `chunk_space(length)`
Header, bytes and block checksums: everything a chunk takes in its segment. `count_chunks`, `allocate` and compaction count with it.

#### `seal_chunk(chunk)`
Takes a string with room for the header and then the bytes. Fills the header, appends the block checksums, and returns the checksum of the bytes. The one of the chunk is joined from those of its blocks. Used by `WriterCore::flush` and `CompactTask::copy`, so compaction gives block checksums to old chunks.

#### `decode_blocks(behind, length, crc)`
The block checksums from what lies behind a chunk. Empty when something else lies there, like behind a chunk of a version that had none. The trailer checksum starts from the checksum of the chunk, so a trailer of another chunk never fits.

An older version of Kura reads new chunks without knowing any of this: it goes by the `Location` and never looks at the header or behind the bytes.

### `src/worker.hpp`, `src/worker.cpp` — `Worker`, a loop on a thread of its own

#### `Worker::Worker()`
Starts a thread with a `Loop` (64 entries) and an hourly timer without work, because a post alone does not keep `run()` going. It waits until the loop is there. If the loop can not be made, the `std::system_error` comes out of the constructor.

#### `Worker::~Worker()`
Stops the timer with a post. The loop then turns until the kernel has nothing of it anymore, so no write or rename is left half way, and the thread is joined. If the last owner is a function on the loop itself the thread is detached, a thread can not wait for itself.

#### `Worker::loop()`
The loop. Other threads may only `post` to it.

### `src/engine.hpp` — engine types (read together with `engine.cpp`)

This is not in the file list of this chunk by name but it is the contract of `engine.cpp`, so its pieces are described here. All in `kura::detail`.

#### `failing_syncs` (inline atomic int)
Tests set it so that that many fsyncs of files report failure, like a disk that lost pages. The store itself never sets it. Read in `sync_all`.

#### `room_of_disk`, `log_tries`, `before_step`
More hooks of the tests. `room_of_disk` (below zero: ask the disk) is the free space `has_room` believes in. `log_tries` (60) is how many failed tries of a log record its caller waits for. `before_step` runs before every step of a walk over the objects, while the lock is free.

#### `kChunkHeader` (12), `kInlineLimit` (64 KiB), `kInlineWeight` (16)
`kChunkHeader` and `kInlineLimit` are in `chunk.hpp`. See the constants table.

#### `Location`
Where a chunk is: `segment` id, `offset` (points past the header), `length`, `crc`. Has `operator==`.

#### `Object`, `Part`, `Upload`
`Object` is `ObjectInfo` plus its chunk list. An object in the memory never changes: `ObjectMap` holds `shared_ptr<const Object>`, a new version takes the place of the old one, and whoever holds one can read it without the lock. `Part` is `size`, a 32 byte SHA-256 `hash` and chunks. `Upload` is bucket, key, options, a map of number to `Part`, `bytes` (what the parts hold) and `used` (when somebody last wrote a part).

#### `Cursor`
A place in a walk over all the objects: the bucket and key of the last one. `next_objects` goes on behind it.

#### `Segment`
A segment file: `id`, `path`, `file`, `size` (bytes given out), `live` (bytes that objects and parts still use), `upload_refs` (chunks of parts, compaction leaves such a segment alone), `leases` (writers that wrote here and did not finish). The engine mutex guards the numbers.

#### `Lease`
A guard held by a writer. While it exists, its segment cannot be compacted. The destructor calls `Engine::release`.

#### `LogFile`
A log file: `first` (its number), `path`, `file`, `size`, `last_sequence`. A snapshot that covers its last sequence makes it garbage.

#### `LogWrite`
A record on its way to the log: file wrapper (of the loop that writes right now), record bytes, log, `file_offset`, `start`/`end` (virtual positions), the loop of the caller, callback, `answered` (the caller got its failure, the tries go on without it), `tries`, retry `timer` (of the loop of the keeper).

#### `Allocation`
Result of `allocate`: the segment, the `offset` of the header, and a `Lease`.

#### `SyncWaiter` and `SyncState`
`SyncWaiter` is a loop, the position or generation it needs, and a callback. `SyncState` has `durable` (everything up to here is on disk), `running` and the waiters. There are two states: `log_sync_` and `data_sync_`.

#### `enum class RecordType`
`CreateBucket=1`, `DropBucket=2`, `Put=3`, `Delete=4`, `BeginUpload=5`, `PutPart=6`, `AbortUpload=7`, `CompleteUpload=8`, `Relocate=9`, `PutInline=10`. These numbers are on disk. Never renumber.

#### `Repair`
A chunk found in a log by a replay: segment, header offset, and a view of header+payload in the log that is being read. The open step writes these back before it reads the next log, because the segment may have lost them in a power cut.

#### `WriterCore` and `ReaderCore`
The shared state behind `ObjectWriter` and `ObjectReader`. Their methods are defined in `io.cpp` (part 2). Fields of the writer: `dropped`, `busy`, `finished`, the pending `chunk`, the `inline_chunk`, collected `chunks` and `leases`, a running `Sha256`, `size`, and `generation`. For the reader: `object`, the `segments` of its range, `position`, `end`, the `index` and `start` of the current chunk, and a `cache` of its bytes.

#### `Engine` class
Inherits `enable_shared_from_this`. Public API mirrors `Store`, plus `close` and helpers for writers (`allocate`, `mark_written`, `sync_data`, `commit_put`, `commit_part`, `release`). Private: `commit`, `write_log`, `logged`, `retry_log`, `apply`, `count_chunks`, `place_object`, `drop_object`, `find_object`, `hold_segments`, `next_objects`, `has_room`, `old_uploads`, `abort_uploads`, `remember`, `request_log_sync`, `run_data_sync`, `run_log_sync`, `finish_sync`, `open_segment`, `open_log`, `decode_snapshot`, `replay`, `maybe_snapshot`, `start_snapshot`, `on_keeper`. Friends `OpenTask` (in `open.cpp`), `SnapshotTask` and `CompactTask`.

### `src/engine.cpp` — the engine

#### Constants at the top
The formats (`kSnapshotMagic`, `kSnapshotVersion`, `kSnapshotHeader`, `kRecordHeader`, `kRecordPrefix`), the limits (`kMaxKeySize`, `kMaxMetadataSize`, `kMaxPartNumber`, `kMaxPage`, `kMaxChangeBytes`), the waits (`kLogRetryEvery`, `kSnapshotRetryAfter`), the sizes of a step (`kSnapshotPiece`, `kStepObjects`, `kStepChunks`, `kBatchMoves`, `kBatchBytes`) and the shares of the reserve (`kRecordShare`, `kKeeperShare`, `kSmallDiskShare`). See the table.

#### Anonymous namespace helpers

##### `fail(error)`
Returns `std::unexpected(error)`. A short way to write error returns.

##### `now_ms()`
Unix time in milliseconds from `system_clock`. Used for `created_ms` of multipart objects.

##### `records_behind(bytes, last)`
Counts the whole records in what is left of a log behind the place where its replay stopped. It looks at every byte as a possible start. Only a place with a length that fits, a type there is and a sequence that comes soon after `last` (`kMostMissing`, about a million) gets its checksum computed; a match counts, and the search goes on behind it. Zeros and half a record give 0.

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

##### `valid_chunks(chunks)`
Could a store have given these places out: a segment number that is not the last possible one, a length above 0, an offset behind the chunk header, and an end that does not overflow. Checked for every record and every object of a snapshot.

##### `encode_object(out, object)` / `decode_object(in)`
Bucket, key, size, etag, options (type and metadata), `created_ms`, chunks. The sequence is not included, the record carries it (the snapshot adds it by hand after each object).

##### `encode_part(out, part)` / `decode_part(in)`
Size, the 32 byte hash as text, chunks. If the stored hash is not 32 bytes the hash stays zero.

##### `info_of(id, upload)`, `etag_of(upload, numbers)`
The `UploadInfo` of an upload, and the etag of an object made of these parts: the hex of the SHA-256 over the part hashes, a dash and the part count.

##### `grows(type)`, `weight_of(record_bytes, inline_bytes)`
Does a record make the store hold more (a new bucket, object, upload or part), and what a record counts toward the next snapshot.

##### `frame(type, sequence, payload)`
Builds a log record: `u32` length of body, `u32` CRC-32C of body, then body = type byte + `u64` sequence + payload. A torn (half written) record fails the CRC and the replay stops there.

##### `random_id()`
16 random bytes from `std::random_device`, as 32 hex characters. Used as the upload id.

##### `sync_all(loop, fds, done)`
Fsyncs a list of file descriptors (`std::vector<int>`) on a loop and calls `done(true/false)` once when all finished. It makes a shared `Round` that owns temporary `File` wrappers (not owning the fd: the `false` argument) so they live until their callbacks ran. It also reads `failing_syncs` so tests can inject failures. An empty list calls `done(true)` at once.

##### `sync_folder(loop, folder, done)`
Takes an already open `File` of the folder (not a path), wraps its fd in a non-owning `File` and calls `sync(callback, false)`. The `false` is the `data_only` flag of Tsunagi's `File::sync` (default `true`), so this asks for a full sync, not only the data. Calls `done(true/false)`. Needed so a new or removed file name survives a crash. Callers: `open_segment` (data folder), `open_log` (log folder), `snapshot` (root folder), `CompactTask::remove` (data folder).

#### `kura::detail::is_full(problem)`
Did a write fail because there was no room: `ENOSPC`, `EDQUOT` or `EFBIG`.

#### `kura::detail::run_on(target, current, function)`
If target is the current loop, call at once. Else `target->post(function)`. Used to deliver callbacks on the loop the caller gave.

#### `Lease::~Lease()`
Calls `engine->release(*segment)`.

#### `Engine::Engine(options)`
Stores options and starts two `Worker` threads. `syncer_` runs the rounds of fsync: the loop of a caller may stop when its work ends, and then waiters of other loops would never be answered. `keeper_` runs the snapshots: a commit starts them, and neither its caller nor the fsyncs wait for all the objects. It also tries log records again that found no room. Throws `std::system_error` if a loop can not be made.

#### `Engine::~Engine()`
Nothing of its own: the members end the two threads (see `Worker::~Worker` for the case that this runs on one of them). `close` was called before, by the `Store`.

#### `Engine::close()`
Called by `Store::~Store`. Takes `keeper_` out under the lock and ends it outside of it. A running snapshot stops at its next step, `on_keeper` drops what still comes. A log record that waits for room is given up: written later it could reach a log that another store has read already. The try that is in the kernel ends first, then its caller and those behind it get `Io`. After the call nothing of the store works in its folder on its own, another store can open it at once. Writers that are still open can finish.

#### `Engine::on_keeper(function)`
Posts to the keeper, or drops the function when the store was closed. The answers of the syncs reach a snapshot this way.

#### `Engine::has_room(bytes, share)`
Does the disk hold so many bytes more and keep a part of the reserve free. Asks the disk with `fstatvfs` (a disk that can't be asked isn't refused). The reserve is `keep_free`, or a twentieth of a small disk, divided by `share`: 1 for the chunks of new objects, 2 for the records of new things, 4 for snapshots and compaction. Records of deletes, moves and completed uploads don't ask, they are what gives room back.

#### `Engine::options()`
Returns the options.

#### `Engine::release(segment)`
Locks and decrements `segment.leases`. Called from `Lease`'s destructor.

#### `Engine::count_chunks(chunks, sign, upload)`
Adjusts the `live` byte count of each chunk's segment by `sign * chunk_space(length)`. With `upload` true it also changes `upload_refs`. When adding (`sign > 0`) it also raises `next_segment_` above every segment number seen, so a number named by the log is never reused for a new segment even if compaction removed the file. A chunk whose segment is unknown is skipped. Callers: `apply`, `place_object`, `drop_object`, `decode_snapshot`.

#### `Engine::remember(kind, sequence, bucket, key)`
Appends to the `changes_` deque. If it has more than `kept_changes` entries, or their names take more than `kMaxChangeBytes`, the oldest are dropped and `changes_floor_` becomes the sequence of the dropped one. `changes()` uses the floor to say `TooOld`.

#### `Engine::place_object(objects, object)`
Puts an object in its map as `shared_ptr<const Object>`: adds its chunks, drops the old version, and keeps `object_count_` and `object_bytes_` for `stats()`.

#### `Engine::drop_object(objects, object)`
Takes an object out: gives its chunks back and lowers the numbers.

#### `Engine::apply(type, sequence, payload)`
The only place that changes memory because of a record. Runs for live commits (under the lock) and for log replay. It decodes first: a record that no store could have written (too short, an impossible place of a chunk, an unknown type) changes nothing and gives false, and the open then stops with `Corrupt`.

A snapshot is written while the store goes on, so a replay can meet a record whose change the snapshot already holds. Applied once more it must end in the same memory, and `remember` runs even when nothing is left to do.
- `CreateBucket`: creates the empty bucket and remembers it.
- `DropBucket`: drops what is in it (only a snapshot that saw a later bucket of the name has objects here), erases it and remembers it.
- `Put`, `PutInline`: remembers and `place_object`. `PutInline` also holds the chunk bytes: while replaying, if the object has one chunk and the stored bytes have the right size, they go into `repairs_` so open can write them back to the segment.
- `Delete`: `drop_object` if the key is there, and remember.
- `BeginUpload`: stores a new `Upload` under its id, parts that a snapshot already had under it are given back first.
- `PutPart`: if the upload exists, subtract the old part with that number, add the new one (counted as upload refs), store it.
- `AbortUpload`: subtract all parts and erase the upload.
- `CompleteUpload`: reads id, the part numbers and the object. If the upload is gone the snapshot saw it completed: only remember. While replaying, an object whose parts are missing or don't give its etag stays out and the upload keeps what it has. Otherwise appends all part chunks to the object chunks (no copy), subtracts the part refs, erases the upload, remembers a Put and `place_object`.
- `Relocate`: a list of moves made by compaction. The moves of one object follow each other: the object is copied once, put in the place of the old one, and gets its new locations. A move is skipped if the bucket or object is gone, its sequence differs from the recorded version, the index is out of range or the current chunk is not the recorded "from".

#### `Engine::commit(loop, type, payload, check, after_apply, callback, inline_bytes)`
The core write path. A record that makes the store hold more is refused with `NoSpace` when the disk is nearly full. Under one lock: refuse with `Io` if the store is `broken_`, `stalled_` (a log write is being retried) or has no log; else run `check()` (may refuse with a specific error). If allowed: take the next sequence, call `apply`, call `after_apply` (used to read the new `ObjectInfo` out of memory), build the framed record, reserve its place in the current log (`log->size`, `log_position_`), register it in `log_writes_` and add to `log_since_snapshot_` (inline bytes count `kInlineWeight` times less). Then, outside the lock (callbacks never run under the lock because they may call the engine again), it either answers the refusal or makes a `LogWrite` job and calls `write_log`. Note: memory is changed before the disk write, so a failure later marks the store broken.

#### `Engine::write_log(job, loop)`
Writes the record at its fixed offset on a loop: the loop of the caller for the first try, the loop of the keeper for the others. The callback goes to `logged`. Holds a `shared_ptr` to the engine so it stays alive.

#### `Engine::logged(job, loop, problem)`
Handles the result of a log write.

A write that failed goes again to the same place a second later (`retry_log`), and later records stay unanswered, because a restart cannot read past a hole. Meanwhile `stalled_` is above 0 and new commits are refused. After `log_tries` tries nobody waits any longer: the caller and everyone behind this record get `NoSpace`. What they changed may still be kept, like after a crash. A write without room is tried for ever, so the store takes changes again as soon as the disk has some, without a restart. Any other failure ends after `log_tries` tries: `broken_` is set, and all log sync waiters and the caller get `Io`.

A write that worked clears the stall, leaves `log_writes_`, updates `log_written_` (the first position still in the air, or the end) and marks the log file dirty. Then the caller goes on with `request_log_sync` on its own loop, and `maybe_snapshot` after its callback. A record whose caller already left only starts a round for those behind it.

#### `Engine::retry_log(job, loop)`
Runs on the loop of the keeper, the loop of the caller can be gone by then. Sets the timer of the job, which holds only weak pointers.

#### `Engine::request_log_sync(loop, end, callback)`
Waits until the log is durable up to `end`. If `options_.sync` is false it answers at once. Under the lock: if already durable, answer; if broken, answer `Io` (after a failed fsync the next one can say yes for pages the kernel dropped, so nothing new is promised); else queue a waiter and, if no round is running, start one by posting `run_log_sync` to the sync loop. Many writes share one fsync this way. If a record before `end` waits for room and its caller gave up already, the answer is `NoSpace` at once.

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

#### `Engine::allocate(loop, bytes, share, callback)`
Gives room for `bytes` in the current segment: offset = current size, size grows, `leases++`, and a `Lease` is built in place (a temporary would release in its destructor). If it does not fit (or there is no segment), the request is parked in `room_waiters_` and `open_segment` starts (only once, guarded by `opening_segment_`); when the new segment exists, waiters retry `allocate`. If opening failed, they get `Io`. The callback runs outside the lock. It answers `NoSpace` first when the disk has no room (`has_room` with `share`). An empty segment takes any chunk, also one that is bigger than `segment_size`: a store that was opened with smaller segments than before still has to move its old chunks.

#### `Engine::open_segment(loop)`
Takes the next segment id, creates `data/<id>.seg` with `exclusive` (never reuses a file), fsyncs the data folder (the name must survive a crash before anything points into it), then registers it in `segments_` and makes it `current_`. Then wakes all waiters with true or false.

#### `Engine::open_log(loop, done)`
Same for a new log file in `log/`: next number, exclusive create, fsync log folder, then adds to `logs_` and makes it the current `log_`. Used by `snapshot` and (part 2) by open.

#### `Engine::create_bucket`
Validates the name (`InvalidName`), then `commit` a `CreateBucket` record with a check for `BucketExists` and `max_buckets` (`TooMany`).

#### `Engine::drop_bucket`
Forgets the open uploads of an empty bucket first (`abort_uploads`): one that outlived it could put its object into a later bucket of the same name. Then it commits a `DropBucket` record with a check: `BucketNotFound`, or `BucketNotEmpty` for a bucket with objects or an upload that began meanwhile.

#### `Engine::buckets()`
Locks and lists bucket names.

#### `Engine::put(loop, bucket, key, options)`
Checks key and options (`InvalidName`) and that the bucket exists (`BucketNotFound`), then builds a `WriterCore` and returns an `ObjectWriter`. No disk work yet. The bucket is checked again at commit time.

#### `Engine::put_part(loop, upload, number)`
`InvalidPart` if the number is 0 or above `kMaxPartNumber`, `UploadNotFound` if unknown. Copies the upload's bucket and key into a `WriterCore` that has `upload` and `number` set (this is what marks it as a part writer), and notes that the upload is in use.

#### `Engine::commit_put(loop, object, callback, inline_chunk)`
Encodes the object (and the chunk bytes if inline) and commits a `Put` or `PutInline` record. The check is that the bucket still exists. `after_apply` copies the stored `ObjectInfo` (with the real sequence) into a result. The callback gets that info or the error. Called by `WriterCore::finish`.

#### `Engine::commit_part(loop, upload, number, part, callback)`
Commits a `PutPart` record. The check is that the upload still exists and that its parts together, with this one in place of an old one of the number, stay within `max_object_size` (`TooLarge`). The callback gets an `ObjectInfo` with only `size` and `etag` (hex of the part hash).

#### `Engine::get(loop, bucket, key, range)`
Finds the object (`find_object`) and works on it without the lock: checks the range (if `offset > size` or `length > size - offset` it is `InvalidRange`, written to avoid overflow), finds the chunk the range starts in, and compares the sum of the chunks with the size of the object (`Corrupt`). Then `hold_segments` takes the segments of the range. Compaction can move the object between the two locks, so a missing segment means another look: only the same object again is `Corrupt`. Returns an `ObjectReader`.

#### `Engine::find_object(bucket, key)`
Under the lock: `BucketNotFound`, `NotFound`, or the shared object.

#### `Engine::hold_segments(reader)`
Under the lock: gives the reader a `shared_ptr` to each segment of its range, so that compaction or delete cannot pull the file away. False if a segment is gone or ends before a chunk of the range.

#### `Engine::next_objects(cursor)`
The next step of a walk over all objects: up to `kStepObjects` objects of one bucket (fewer when they have many chunks, `kStepChunks`). The lock is held only to collect the pointers. The walk goes on behind the last key, so it sees every object that is there all the time, and may see or miss one that comes or goes meanwhile. Snapshot and compaction use it.

#### `Engine::head(bucket, key)`
`BucketNotFound`, `NotFound`, or the info.

#### `Engine::remove(loop, bucket, key, callback)`
Commits a `Delete` record, check gives `BucketNotFound` or `NotFound`. The chunks only become garbage; compaction frees the disk.

#### `Engine::list(bucket, prefix, after, limit)`
Objects are in a sorted map. Start at `lower_bound(prefix)`, or `upper_bound(after)` when `after` is set (and if `after` is smaller than `prefix`, start from the prefix). Walk while keys start with the prefix, `kMaxPage` objects at most. Under the lock it only collects pointers. When the page is full and there is one more object, `next` is the last key of the page. Example: keys a1,a2,a3, limit 2: first page [a1,a2] next "a2"; second call with after "a2" gives [a3] and no next. Limit 0 gives an empty page without `next`: there is no key to go on from.

#### `Engine::begin_upload(loop, bucket, key, options, callback)`
Validates key and options. When `max_uploads` is reached it forgets the uploads that are older than `upload_lifetime` first. Then it makes a random id, commits a `BeginUpload` record (check: the bucket exists and there is room for one more upload, else `TooMany`), and answers with the id.

#### `Engine::old_uploads()`, `Engine::abort_uploads(loop, ids, then)`
The ids of the uploads that got no part for `upload_lifetime`, and the way to forget a list of them: all `AbortUpload` records at once, they share one fsync, then `then` runs.

#### `Engine::find_upload(upload)`, `Engine::uploads(bucket)`
What is known about one upload (`UploadNotFound`), and about all of a bucket.

#### `Engine::complete_upload(loop, upload_id, numbers, callback)`
First pass under the lock builds the object without committing: errors are `UploadNotFound`, `InvalidPart` (empty list, missing part, or a number repeated) and `TooLarge`. It sums part sizes, notes size and hash of every part, and takes the etag from `etag_of` (like S3). It copies content type and metadata and sets `created_ms`. Then it commits a `CompleteUpload` record. The parts may change between the two, so the commit compares size and hash of every part again under its lock: a part that was replaced since then gives `InvalidPart`, and the caller can complete the upload again. The chunk list is not built here: `apply` joins the chunks of the parts. The etag is therefore not the hash of the whole bytes.

#### `Engine::abort_upload(loop, upload, callback)`
Commits `AbortUpload`; the check gives `UploadNotFound`.

#### `Engine::changes(after, limit)`
`TooOld` if `after < changes_floor_`. Else up to `limit` (and `kMaxPage`) changes with sequence greater than `after`, in order. The start is found with a binary search.

#### `Engine::stats()`
Under the lock: numbers that are kept all the time (`object_count_`, `object_bytes_`), the sizes of the maps and the sum of the segment sizes. It walks the segments, never the objects.

#### `Engine::decode_snapshot(bytes)`
False if too short, if the CRC at the end does not match, if magic/version differ, or if an object or part has an impossible place. Restores `sequence_`, `snapshot_sequence_`, `changes_floor_` (at least `sequence_`, since the change list is not in the snapshot), `next_segment_` and all buckets, objects (counting chunks) and uploads. A bucket comes many times with a few objects each, its pieces add up. Returns true only if the decoder is `ok()` and `done()` (every byte consumed). When it returns false the open drops the engine.

#### `Engine::replay(bytes, log)`
Walks a log file in memory. Each record: needs at least header+prefix bytes, a sane length, and a matching CRC, else it stops (a torn tail). Records at or below the current `sequence_` are skipped (the snapshot already has them) but still raise `log.last_sequence`. Others tell `count_hole` their number, go through `apply`, set `sequence_` and count toward the next snapshot, so a store that starts often doesn't keep every log. `replaying_` is true during the loop so `apply` collects repairs. False when `apply` refused a record: it was whole, but no store wrote it. Behind the place where it stopped it asks `records_behind`. Half a record at the end of a log is what a crash leaves and says nothing. Whole records behind a broken one are counted in `unread_records_` and not read, because one of them may build on the broken one; the log is marked `torn`, and the next change takes a snapshot, so this log isn't read again.

#### `Engine::count_hole(sequence)`
Every record has the number after the one before it, also from one log to the next. When `sequence` is higher than that, the ones between are missing: the last records of a log can break without anything whole behind them, and only the number of the next log tells. They are added to `unread_records_`, without those `replay` counted behind the broken place of the log before (`unread_before_`). The last log that has records is marked `torn`, a start that wrote nothing leaves an empty one between, and the next change takes a snapshot, like for a log that is broken in the middle.

#### `Engine::maybe_snapshot()`
If no snapshot is running, the store is not closed, and `log_since_snapshot_ >= snapshot_after`, starts one without a callback. After one that failed it waits `kSnapshotRetryAfter`. Called after every successful log sync.

#### `Engine::snapshot(loop, callback)`
Refuses with `Io` when the store is broken (memory could hold changes the disk lost), `Busy` when another snapshot runs. Else `start_snapshot`, and the answer is posted to the loop of the caller.

#### `Engine::start_snapshot(callback)`
Posts a new `SnapshotTask` to the keeper.

#### `SnapshotTask` (struct, in `kura::detail`)
Writes the memory as one file on the loop of the keeper, while everything else goes on.

The file is not a picture of one moment: the walk takes the lock only for a few objects at a time, so it holds some changes that came after its start and misses others. That is fine, because the log of everything since the start stays, and a replay over the file ends in the right memory whatever part of the changes it has seen. Two rules make that true. The uploads are walked before the objects: an upload that is completed meanwhile is then in the file as one of the two at least. And the file takes its place only when every record whose change it may have seen is on the disk.
- `start()`: checks the room, opens a new log unless the current one is empty, so every old log is covered.
- `begin()`: notes the last sequence (`covered`), writes a piece without objects for every bucket, encodes the uploads (`next_upload`, one at a time), removes an old `snapshot.tmp` and creates a new one (`exclusive`, `no_follow`).
- `fill()`: takes steps with `next_objects`, encodes them without the lock, and sends about 1 MiB at a time with `append`.
- `end()`: notes how far the log and the segments were written, adds the uploads, the checksum and last the header with the count of the pieces (`crc32c_join` makes the checksum of both).
- `wait()`: `sync_data` (small objects may only be safe in a log so far), then `request_log_sync`.
- `replace()`: fsyncs the file, renames it to `snapshot` (atomic swap), fsyncs the root folder.
- `drop_logs()`: deletes the logs that are not the current one and have `last_sequence <= covered`. A `torn` one is renamed to `.log.broken` in place of that: whoever looks for what is missing finds the records there. The store never reads or deletes such a file.
- `write()` stops for `NoSpace` before the disk is full, `stopped()` ends the work when the store was closed.
- `finish(result)`: clears `snapshotting_`. After a failure `snapshot.tmp` is removed and the next automatic snapshot waits a minute.

#### `CompactTask` (struct, in `kura::detail`)
The state of one compaction, it runs on the loop of the caller. It empties one segment after the other: each gives its room back before the next one needs some, and a failure leaves only itself behind. Holds the `candidates` (a segment, its `Move`s and the bytes of their copies), the `cursor` of the walk, the batch `first` to `last`, leases for the new copies, the last written generation and the `result`.
- `start(live_below)`: under the lock `Busy` if one is running, `Io` if broken, `Corrupt` if the open found unread records; else `choose` and set `compacting_`. Then `walk`.
- `choose(live_below)`: the caller holds the lock. A segment is a candidate if it is not current, has no leases and no upload refs, and holds nothing alive or less than `size * live_below`. The emptiest come first.
- `walk()`: finds the chunks in the candidates with `next_objects`, one step per turn of the loop (`next_tick`), so everything else on the loop goes on. Not needed when no candidate holds anything alive.
- `next_candidate()`: skips segments whose copies don't fit on the disk (`has_room`).
- `next_batch()`: up to `kBatchMoves` moves or `kBatchBytes`, then `copy`. Without moves left, `drop`.
- `copy(index)`: reads the chunk bytes after a header gap, `seal_chunk` makes header and block checksums and gives the checksum to compare. A chunk that cannot be read or fails the CRC is left where it is (`to = from`), so a reader will see the same problem. Otherwise `allocate`s room, writes it, records `to`, keeps the lease, calls `mark_written`, then goes on. An allocate or write failure ends the whole task.
- `point()`: `sync_data` so the copies are on the disk before anything points to them, then one `Relocate` record for the batch.
- `drop()`: under the lock erases the segment if nothing uses it. Then it waits for the log: the record that let go of its last bytes can still be in the air, and a crash before it is on the disk brings the object back. Only then the file is unlinked.
- `sync_names()`: fsyncs the data folder and finishes. `NoSpace` when segments were skipped and none was removed.
- `finish(answer)`: clears `compacting_` and answers once.

A reader that already holds a removed segment keeps reading, since it holds a `shared_ptr` to the open file.

#### `Engine::compact(loop, live_below, callback)`
Forgets the uploads that are older than `upload_lifetime` first, their parts hold segments. Then makes the task and calls its `start`.

## Settings, constants and limits

| Name | Value | Meaning |
|---|---|---|
| `Options::chunk_size` | 1 MiB | Size of a chunk, the most memory of an open writer |
| `Options::segment_size` | 1 GiB | Max size of one segment file |
| `Options::max_object_size` | 64 GiB | Largest object |
| `Options::snapshot_after` | 64 MiB | Weighted log bytes before an automatic snapshot |
| `Options::kept_changes` | 100000 | Changes kept for replicas |
| `Options::sync` | true | fsync before answering; off only in tests |
| `Options::keep_free` | 64 MiB | What new objects leave free on the disk, a twentieth of a small one |
| `Options::max_buckets`, `max_uploads` | 10000 | More give `TooMany` |
| `Options::upload_lifetime` | 7 days | An upload without a part for so long is forgotten |
| `kMaxPartNumber` | 10000 | Highest number of a part |
| `kMaxPage` | 10000 | Most entries of one `list` or `changes` |
| `kMaxChangeBytes` | 32 MiB | Names in the kept changes |
| `kStepObjects`, `kStepChunks` | 256, 16384 | A step of a walk over the objects ends after so many |
| `kSnapshotPiece` | 1 MiB | A snapshot is written in pieces of about this size |
| `kSnapshotRetryAfter` | 60 s | Pause after a snapshot that failed |
| `kBatchMoves`, `kBatchBytes` | 1024, 32 MiB | Moves of one `Relocate` record |
| `kMostMissing` | 1048576 | How far the sequence of a record behind a broken place may be from the last one |
| `kRecordShare`, `kKeeperShare` | 2, 4 | A record of something new leaves half of the reserve free, snapshot and compaction a quarter |
| `kBlockSize` | 16 KiB | Piece of a chunk above `kInlineLimit` with a checksum of its own |
| `kMaxKeySize` | 1024 | Longest key in bytes |
| `kMaxMetadataSize` | 2048 | Content type plus all metadata names and values |
| bucket name | 3 to 63 chars | `a-z 0-9 . -`, not starting or ending with `.` or `-` |
| `kChunkHeader` | 12 | Magic (4) + length (4) + CRC (4) before every chunk |
| `kChunkMagic` | `0x3148484b` | Start marker of a chunk (`chunk.cpp`) |
| `kBlocksMagic` | `0x4248484b` | Start marker of the block checksums behind a chunk (`chunk.cpp`) |
| `kInlineLimit` | 64 KiB | One chunk objects up to this also travel inside the log record |
| `kInlineWeight` | 16 | Inline bytes count this much less toward the snapshot trigger |
| `kRecordHeader` | 8 | Length and CRC of a log record |
| `kRecordPrefix` | 9 | Type (1) and sequence (8), covered by the CRC |
| `kSnapshotMagic` | `0x53484b4b` | Marks a snapshot file |
| `kSnapshotVersion` | 1 | Snapshot layout version |
| `log_tries` | 60 | Tries of a failed log write before its caller hears of it |
| `kLogRetryEvery` | 1 second | Pause between those tries |
| `kCastagnoli` | `0x82f63b78` | CRC-32C polynomial (reflected) |
| worker loop entries | 64 | Size of the loops of the store's own threads |
| worker timer | 1 hour | No-op timer that keeps such a loop running |
| upload id | 32 hex chars | From 16 random bytes |
| files | `data/%08x.seg`, `log/%016x.log`, `log/%016x.log.broken`, `snapshot`, `snapshot.tmp` | Layout of the store folder |

## Things that bite

- Never run a callback under the engine mutex. `commit`, `allocate`, `finish_sync` and others copy what they need, unlock, and only then call back. Keep that rule.
- `apply` is shared by live commits and replay. A change to `apply` changes how old logs are read. The record layouts and `RecordType` numbers are on disk and must not change; add a new type with the next number instead.
- Memory is changed before the log write finishes. A log write that fails for good (not for lack of room) sets `broken_`, and from then on all writes, snapshots and compactions fail with `Io`. Only reopening the store fixes it.
- A failed log write is retried in the same place and new commits are refused (`stalled_`) meanwhile. This is on purpose, a hole in the log would lose everything after it.
- After any failed fsync the store is marked broken, because the next fsync can succeed for pages the kernel dropped.
- Sync rounds run on the engine's own thread and loop. Waiters are answered on their own loops with `run_on`. The last owner of the engine can be that thread, so the destructor detaches in that case.
- `next_segment_` must never go down or reuse a number the log still names. `count_chunks` and the snapshot keep it safe.
- Compaction skips segments with `leases` or `upload_refs`. Part chunks stay where they are until the upload is completed or aborted.
- `CompleteUpload` does not copy bytes, so the object shares chunk locations with the parts. The multipart etag is not the SHA-256 of the whole content.
- An object in the memory is never changed in place, others may be reading it. Make a new one and put it in the map, like `Relocate` does.
- A replay can meet a record whose change the snapshot already holds. A new case in `apply` has to end in the same memory when it is applied twice.
- A snapshot walks the uploads before the objects. A new kind of state that turns into another one needs the same care about the order.
- The `Decoder` views the buffer, it does not copy. Keep the buffer alive while decoding.
- `Sha256::update` and `finish` ignore OpenSSL errors.
- `file(GLOB_RECURSE ...)` means new source files need no CMake edit, but a deleted file needs a reconfigure.

## How to change it

1. Add a new log record type (for example a "rename object"): add a value to `RecordType` in `src/engine.hpp` with the next number (11). Add a `case` in `Engine::apply` in `engine.cpp`. Write a public method (in `store.hpp`, `store.cpp`, `Engine` in `engine.hpp`) that builds the payload with `Encoder` and calls `commit` with a `check` lambda. If it changes what replicas see, call `remember`. If it touches chunks, keep `count_chunks` right. Add a test in `tests/store_test.cpp` and a crash test.
2. Add a new error: add it to `enum class Error` in `include/kura/store.hpp` and to `describe` in `src/store.cpp`. Return it with `fail(...)` from `engine.cpp`.
3. Add a new option: add the field to `Options` in `store.hpp` with a default, check it in `Engine::open` validation in `src/open.cpp` if it needs rules, then read it through `options_` in `engine.cpp`.
4. Change the snapshot layout: bump `kSnapshotVersion` and keep `decode_snapshot` able to read the old version. Edit `SnapshotTask` and `decode_snapshot` together. An older Kura can not open a newer version, so a rollback needs a plan.
5. Change the compaction choice: edit `CompactTask::choose` (the segment filter and the `live_below` rule). The walk, copy, point and drop steps do not need to change.
