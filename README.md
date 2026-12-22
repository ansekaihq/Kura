# Kura

An object store on one disk, in C++23 on [Tsunagi](https://github.com/ansekaihq/Tsunagi). It keeps buckets of objects like S3 does: put, get with a range, head, delete, list by prefix and uploads in parts. It is the store under the files and the disk cache of [Ansekai](https://github.com/ansekaihq/Ansekai).

A write is acknowledged only once it is on the disk. A store that crashed or lost its power opens again at its last finished write, and every byte it gives back was checked against its checksum.

## Use

```cpp
#include "kura/kura.hpp"
#include "tsunagi/tsunagi.hpp"

#include <chrono>
#include <iostream>

int main()
{
    tsunagi::Loop loop;

    // The store answers through post(), which doesn't keep run() going: a server has its listeners for that, this has a timer
    tsunagi::Timer keep(loop);

    keep.every(std::chrono::seconds(1), [] {});

    kura::Store::open(loop, {.path = "/var/lib/game/objects"}, [&loop](auto opened)
    {
        if (!opened)
        {
            std::cerr << "open failed: " << kura::describe(opened.error()) << std::endl;
            loop.stop();
            return;
        }

        auto store = *opened;

        // A bucket made by an earlier run is there already
        store->create_bucket(loop, "saves", [&loop, store](auto)
        {
            store->put_bytes(loop, "saves", "player-7/slot-1", "level 3", {}, [&loop, store](auto info)
            {
                if (info)
                {
                    std::cout << info->size << " bytes, etag " << info->etag << std::endl;
                }

                loop.stop();
            });
        });
    });

    loop.run();
}
```

Every call names the loop of the thread it runs on, and its callback runs on that loop. The disk work runs on threads of the store and comes back to that loop with `post()`, which doesn't keep `run()` going by itself. A store can be used from many threads at once, each with its own loop. A result is a `std::expected` whose error is a `kura::Error`, like `NotFound` or `Corrupt`, and `kura::describe` gives its name for a log.

### Big objects

`put` gives an `ObjectWriter` that takes the bytes in pieces, nothing is visible until `finish`. `get` gives an `ObjectReader` that fills a buffer at a time, and it keeps reading an object that was deleted meanwhile. `get` takes a range too.

An upload in parts starts with `begin_upload`, each part comes with `put_part` and can come from another request, a part number that comes again replaces the old part. `complete_upload` joins the parts in the order given without copying a byte, `abort_upload` forgets them.

### On the disk

Objects are written to segments, and a log records each change. The log turns into a snapshot after `snapshot_after` bytes, so a start reads less. Every chunk carries a CRC32C of its bytes, and the SHA-256 of the whole object is its etag.

`compact` rewrites segments that are mostly garbage, everything else keeps running meanwhile. `stats` gives the buckets, the objects, the bytes they hold and the bytes the segments take.

### Following a store

Each change has a sequence number that only grows. `changes(after)` gives the changes after a number, so a replica replays them in order and fetches the bytes of a put with `get`. A store keeps `kept_changes` of them, a replica that falls further behind gets `TooOld` and copies everything again.

### Options

| Option | Default | Does |
| --- | --- | --- |
| `path` | | A folder that only this store uses |
| `chunk_size` | 1 MB | Bytes in memory for every open writer |
| `segment_size` | 1 GB | Size of a segment file |
| `max_object_size` | 64 GB | The largest object |
| `snapshot_after` | 64 MB | Log bytes before a snapshot replaces the log |
| `kept_changes` | 100000 | Changes that a replica can ask for |
| `sync` | `true` | Only tests turn it off, a crash would lose acknowledged writes |

## Build

It needs Linux, liburing, OpenSSL and a compiler with C++23. Tsunagi must be next to this repository, or `TSUNAGI_DIR` must point to it.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

A project that uses it adds it with `add_subdirectory` and links `kura`, a project that has Tsunagi already keeps its own.

## Tests

```sh
ctest --test-dir build --output-on-failure
```

| Test | Does |
| --- | --- |
| `store_test` | Every call of the store, uploads in parts, listing, restarts, compaction, the changes for a replica, a flipped byte, a torn log and a failed fsync |
| `checksum_test` | The checksums against known values |
| `crash_test` | A process killed while it writes, deletes, compacts and snapshots opens again with every write it acknowledged |
| `disk_full_test` | A record that finds no room on the disk waits, the store answers meanwhile and writes it once there is room |
| `power_test` | Power cuts on a file system that forgets what wasn't synced and fails an fsync like Linux does, it needs FUSE 3 |

`-DKURA_SANITIZE=ON` builds with the address and undefined behavior sanitizers. `benchmarks/store_bench` measures a real disk, nothing runs it by itself:

```sh
./build/store_bench <an empty folder on the disk to measure> [threads]
```

## Documentation

- [Guide](guide/README.md), Turkish [guide/README.tr.md](guide/README.tr.md): every module, file and function in plain words, next to the `ARCHITECTURE.md` files
- [CONTRIBUTING.md](CONTRIBUTING.md), Turkish [CONTRIBUTING.tr.md](CONTRIBUTING.tr.md): how to change the code and send it
- [Threat model of Ansekai](https://github.com/ansekaihq/Ansekai/blob/main/THREAT_MODEL.md): what is trusted, what is attacked and what stops it

## License

[Apache-2.0](LICENSE), see [NOTICE](NOTICE).
