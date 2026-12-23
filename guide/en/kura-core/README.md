# kura-core — module index

## What this module is

Ansekai is a game backend platform. Tsunagi is the network and file engine under it, built on io_uring (a Linux way to ask the kernel for I/O without blocking). A `Loop` is one Tsunagi event loop that runs on one thread and runs callbacks.

Kura is the object store of Ansekai. It keeps files, called "objects", on one disk. Objects live in "buckets", which are top-level folders, the same idea as S3. The module `kura-core` is the library itself: a C++23 static library named `kura`. It has the public API (`include/kura/store.hpp`), the engine that keeps everything safe on disk (`src/engine.cpp`), the streaming writer and reader (`src/io.cpp`), the code that opens a store folder again after a start or a crash (`src/open.cpp`), and two small helpers (checksums and byte encoding).

Kura never blocks a loop. Every disk call takes a callback. A write is answered only when it is on the disk. After a crash or a power cut the store opens again at its last finished write, and every byte it returns was checked against a checksum.

Words you will meet:

- **object**: a key, some bytes, a content type and a few metadata pairs.
- **chunk**: the unit of bytes on disk. It has a 12 byte header (magic, length, CRC), then the payload, and above 64 KiB a checksum for every 16 KiB block behind it. A chunk is at most `Options::chunk_size` (default 1 MiB).
- **segment**: a big append-only file (`data/00000001.seg`) that chunks are written into.
- **log**: a file of records (`log/0000000000000001.log`). Every change (create bucket, put, delete...) is one record. After a crash the logs are replayed to rebuild memory.
- **snapshot**: one file (`snapshot`) that holds all of memory. When the log grows big, a snapshot replaces the old logs.
- **sequence**: a counter that grows by one on every change. Replicas (other nodes that copy the store) ask `changes(after)` to follow the history.
- **compaction**: copying live chunks out of segments that are mostly garbage, then deleting the empty segments.
- **multipart upload**: an object sent in numbered parts and joined at the end without copying bytes.
- **group commit**: many writes share one fsync.
- **sync loop**: a private thread with its own `Loop` that the engine uses to run fsync rounds.
- **keeper**: another one, it writes the snapshots and tries log records again that found no room.

## Where it sits in the system

```
Ansekai backend                        Kura (this module)                    Tsunagi / disk
 src/storage/storage.cpp  ---\
 src/storage/routes.cpp   ----+--->  include/kura/store.hpp (Store) -->  Engine  -->  fs::File, Loop, Timer
 src/cache/cache.cpp      ---/                                                         files under Options::path
 include/ansekai/core/disk.hpp
```

- Who calls it: the Storage and cache modules of the Ansekai backend. `storage.cpp` and `routes.cpp` include `kura/kura.hpp`, `core/disk.hpp` includes `kura/store.hpp`, and `cache.cpp` uses `kura::`. The backend build adds Kura with `add_subdirectory` using the path variable `KURA_DIR` (default `../../Kura` next to the backend folder). `storage.cpp` opens it with `kura::Store::open(loop, {.path = path}, ...)` and calls `compact` from its sweep.
- What it calls: Tsunagi (`Loop`, `Timer`, `fs::File`) for all file and timer work, and OpenSSL `Crypto` for SHA-256.
- Tests and the benchmark are a separate module: see [kura-tests](../kura-tests/README.md).

## Files

| File | What it holds | Where in the guide |
|---|---|---|
| `CMakeLists.txt` | builds the `kura` static library, `TSUNAGI_DIR`, `KURA_SANITIZE`, tests only when top-level | [part 1](part-1.md#cmakeliststxt--builds-the-kura-static-library) |
| `include/kura/kura.hpp` | umbrella header, only includes `store.hpp` | [part 1](part-1.md#includekurakurahpp--umbrella-header) |
| `include/kura/store.hpp` | public API: `Error`, `Options`, `ObjectInfo`, `ObjectWriter`, `ObjectReader`, `Store` | [part 1](part-1.md#includekurastorehpp--the-public-api) |
| `src/checksum.hpp` | declarations of `crc32c`, `Sha256`, `to_hex` | [part 1](part-1.md#srcchecksumhpp--checksum-declarations) |
| `src/checksum.cpp` | CRC-32C (tables or SSE4.2) and SHA-256 over OpenSSL | [part 1](part-1.md#srcchecksumcpp--implementations) |
| `src/encoding.hpp` | `Encoder` and `Decoder`: numbers and text as little-endian bytes | [part 1](part-1.md#srcencodinghpp--bytes-in-a-fixed-layout) |
| `src/chunk.hpp`, `src/chunk.cpp` | header and block checksums of a chunk | [part 1](part-1.md#srcchunkhpp-srcchunkcpp--how-a-chunk-lies-in-a-segment) |
| `src/worker.hpp`, `src/worker.cpp` | `Worker`: a loop on a thread of its own | [part 1](part-1.md#srcworkerhpp-srcworkercpp--worker-a-loop-on-a-thread-of-its-own) |
| `src/engine.hpp` | private header: internal structs, `RecordType`, `Engine` class and its fields | [part 1 (short)](part-1.md#srcenginehpp--engine-types-read-together-with-enginecpp), [part 2 (full)](part-2.md#srcenginehpp--private-header-all-internal-types-and-the-engine-class) |
| `src/engine.cpp` | the engine: index in memory, log, snapshot, fsync batching, segments, uploads, compaction | [part 1](part-1.md#srcenginecpp--the-engine) |
| `src/io.cpp` | `WriterCore`, `ReaderCore`, `ObjectWriter`, `ObjectReader` | [part 2](part-2.md#srciocpp--the-streaming-writer-and-reader) |
| `src/open.cpp` | `OpenTask` and `Engine::open`: rebuild memory from the folder | [part 2](part-2.md#srcopencpp--opening-a-store-folder) |
| `src/store.cpp` | `Store` (thin forwarder to `Engine`) and `describe(Error)` | [part 2](part-2.md#srcstorecpp--the-public-store-class) |

Other pages: [part 1](part-1.md) (build, public header, checksums, encoding, engine) and [part 2](part-2.md) (engine header, io, open, store). The architecture page is [src/ARCHITECTURE.md](../../../src/ARCHITECTURE.md). Turkish: [README](../../tr/kura-core/README.md).

## Key concepts

1. **Order of safety.** Chunks reach the segment first, then a log record says "this object now exists", then the caller is answered after the log is on disk. Nothing is visible and no callback fires before that.
2. **One place changes memory.** `Engine::apply` changes the in-memory index for live commits and for log replay. So the live state and the replayed state cannot differ.
3. **Memory is changed before the disk write ends.** If the log write fails for good, the engine is `broken_` and every later write gives `Error::Io` until the store is reopened.
4. **Group commit.** Writes wait for shared fsync rounds that run on the engine's own sync thread.
5. **Inline small objects.** A one-chunk object up to `kInlineLimit` (64 KiB) also travels inside its log record, so one fsync of the log is enough.
6. **Snapshots and old logs.** A snapshot is written to `snapshot.tmp` while the store goes on, renamed to `snapshot`, and then the covered logs are deleted. It may hold some of the changes that came meanwhile, the log behind it brings all of them.
7. **Compaction does not hold the lock.** It looks for chunks a few objects at a time, copies, syncs, records a `Relocate` record per batch, and removes one segment after the other once the log is on the disk.
8. **Room on the disk.** New objects stop with `NoSpace` before the disk is full. Deletes, the log and compaction use the rest, so room can come back.
9. **No callback under the mutex.** Every function copies what it needs, unlocks, then calls back.
10. **On-disk formats are fixed.** `RecordType` numbers, the chunk magic and the snapshot layout must not change; add new numbers instead.

## Reading order for a newcomer

1. This page, then [src/ARCHITECTURE.md](../../../src/ARCHITECTURE.md) for the big picture.
2. `include/kura/store.hpp` in [part 1](part-1.md#includekurastorehpp--the-public-api): what a user can do.
3. [part 2, "How it works from start to finish"](part-2.md#how-it-works-from-start-to-finish): open, write, read.
4. `src/encoding.hpp` and `src/checksum.*` in part 1: small and needed to read the rest.
5. `src/engine.hpp` in part 2 (all the structs and fields in one place).
6. `src/io.cpp` and `src/store.cpp` in part 2: the user-facing writer and reader.
7. `src/engine.cpp` in part 1: `commit`, `write_log`, `logged`, sync rounds, then `snapshot` and `compact`.
8. `src/open.cpp` in part 2: how a crash is repaired.
9. The "Things that bite" sections at the end of both parts.

## Known points that need care

- A moved-from `ObjectWriter` or `ObjectReader` has a null core and is not guarded.
