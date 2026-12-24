# Changelog

## Unreleased

- Snapshots: the store writes them on a thread of its own, a few objects at a time. The commit that started one held the lock for all of them, with a million objects every read and write waited for a second. The file format is the same.
- Compaction: it looks for its chunks a few objects at a time too, empties one segment after the other and checks that the copies fit on the disk. A segment goes only when the log that let go of it is on the disk: a crash in between could bring an object back without its bytes.
- Ranges: a chunk above 64 KB has a checksum for every 16 KB, a small range reads and checks only what it touches instead of the whole chunk of 1 MB. Chunks from before are read as they were and get these with the next compaction, an older version reads the new ones.
- Disk: new objects stop with `NoSpace` while 64 MB are still free (`keep_free`, a twentieth of a small disk), deletes go on. A disk that was full for more than a minute broke the store until its next start; now the callers get `NoSpace` and the store goes on by itself once there is room. A snapshot that fails leaves no half file behind.
- Uploads: a part that is replaced while `complete_upload` joins the parts refuses it with `InvalidPart`, so the size and the etag of an object always belong to its bytes. Part numbers go up to 10000, the parts together hold at most `max_object_size`, `max_uploads` are open at once and one without a new part for 7 days (`upload_lifetime`) is forgotten. `find_upload` and `uploads` tell what is open.
- Buckets: a dropped bucket takes its open uploads along, one could end in a later bucket of the same name. There are 10000 at most (`max_buckets`), more give `TooMany`.
- Writers take memory as their bytes come instead of a whole chunk at once, and a reader lets a chunk go as soon as its range needs no more of it.
- `list` with a limit of 0 gives an empty page. One call of `list` or `changes` gives 10000 entries at most, and the changes kept for replicas take 32 MB of names at most.
- Opening: a record that is whole but says nothing a store could have written stops the open with `Corrupt`, an object that doesn't fit its chunks gives `Corrupt` when it is read. Symlinks in the folders of the store are left alone. The logs are read one at a time, and what they hold counts toward the next snapshot: a store that starts often kept all of them.
- Opening: a log that is broken in the middle no longer passes for one that just ends there. Whole records behind the broken place are counted in `stats().unread_records`, their log stays as `.log.broken` when a snapshot takes its place, and `compact` gives `Corrupt` until the next open, so nothing they point to is lost. After a power cut they are writes that were never acknowledged, without one the disk may be failing.
- Opening: records that are missing at the end of a log that isn't the last one count in `unread_records` too. Nothing whole comes behind them in their file, the number of the next log tells that they were there.
- `stats` doesn't walk over the objects anymore.
- Dropping a store ends a snapshot that is running, its callback doesn't come then. A change that waits for room on the disk fails.
