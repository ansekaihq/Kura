#pragma once

#include "checksum.hpp"
#include "chunk.hpp"
#include "kura/store.hpp"
#include "worker.hpp"

#include "tsunagi/core/loop.hpp"
#include "tsunagi/core/timer.hpp"
#include "tsunagi/fs/file.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace kura::detail
{
    // Tests make this many fsyncs of files fail, like a disk that lost the pages it held; the store itself never sets it
    inline std::atomic<int> failing_syncs{0};

    // Tests give the disk so much room, below zero the store asks the disk
    inline std::atomic<int64_t> room_of_disk{-1};

    // A record of the log that can't be written is tried this many times, a second apart, before its caller hears of it; tests don't wait so long
    inline std::atomic<int> log_tries{60};

    // Tests run something before every step of a walk over the objects, at places where the lock is free
    inline std::function<void()> before_step;

    // Inline bytes count this much less toward the next snapshot, they make a replay read more but apply nothing more
    inline constexpr uint64_t kInlineWeight = 16;

    // Where the bytes of a chunk are, offset points past the header
    struct Location
    {
        uint32_t segment = 0;
        uint64_t offset = 0;
        uint32_t length = 0;
        uint32_t crc = 0;

        bool operator==(const Location &) const = default;
    };

    // An object in the memory never changes, a new version takes its place: who holds one can read it without the lock
    struct Object
    {
        ObjectInfo info;
        std::vector<Location> chunks;
    };

    using ObjectMap = std::map<std::string, std::shared_ptr<const Object>, std::less<>>;

    struct Part
    {
        uint64_t size = 0;
        std::array<uint8_t, 32> hash{};
        std::vector<Location> chunks;
    };

    struct Upload
    {
        std::string bucket;
        std::string key;
        PutOptions options;
        std::map<uint32_t, Part> parts;
        uint64_t bytes = 0;                          // What the parts hold
        std::chrono::steady_clock::time_point used;  // When somebody last wrote a part, a start of the store counts too
    };

    // A place in a walk over all the objects, it goes on behind the last one it gave
    struct Cursor
    {
        std::string bucket;
        std::string key;
    };

    // A file that chunks are added to, readers keep it alive so compaction can drop it under them
    struct Segment
    {
        uint32_t id = 0;
        std::string path;
        tsunagi::fs::File file;
        uint64_t size = 0;        // Bytes given out, the mutex of the engine guards these numbers
        uint64_t live = 0;        // Bytes that objects and parts still point to
        uint32_t upload_refs = 0; // Chunks of parts, compaction leaves such a segment alone
        uint32_t leases = 0;      // Writers that wrote here and didn't finish, their chunks don't count as live yet
    };

    class Engine;
    struct CompactTask;

    // Keeps a segment away from compaction while a writer still needs it
    struct Lease
    {
        std::shared_ptr<Engine> engine;
        std::shared_ptr<Segment> segment;

        ~Lease();
    };

    // A log file, a snapshot that covers its last sequence makes it garbage
    struct LogFile
    {
        uint64_t first = 0;
        std::string path;
        tsunagi::fs::File file;
        uint64_t size = 0;
        uint64_t last_sequence = 0;
        bool torn = false; // Whole records lie behind a broken one, the file is kept under another name
    };

    // A record on its way to the log; one that failed, like on a full disk, is written again at the same place
    struct LogWrite
    {
        std::unique_ptr<tsunagi::fs::File> file; // Of the loop that writes right now
        std::shared_ptr<std::string> record;
        std::shared_ptr<LogFile> log;
        uint64_t file_offset = 0;
        uint64_t start = 0;
        uint64_t end = 0;
        tsunagi::Loop *loop = nullptr; // Of the caller, only the first try runs there
        DoneCallback callback;
        bool answered = false; // Somebody told the caller or is about to, a record without room goes on with its tries after that
        int tries = 0;
        std::unique_ptr<tsunagi::Timer> timer; // Of the loop of the keeper
    };

    struct Allocation
    {
        std::shared_ptr<Segment> segment;
        uint64_t offset = 0; // Of the header
        std::shared_ptr<Lease> lease;
    };

    // Waits on many loops for one fsync, so a burst of writes pays for one sync
    struct SyncWaiter
    {
        tsunagi::Loop *loop;
        uint64_t need;
        DoneCallback callback;
    };

    struct SyncState
    {
        uint64_t durable = 0; // Everything up to this is on the disk
        bool running = false;
        std::vector<SyncWaiter> waiters;
    };

    enum class RecordType : uint8_t
    {
        CreateBucket = 1,
        DropBucket = 2,
        Put = 3,
        Delete = 4,
        BeginUpload = 5,
        PutPart = 6,
        AbortUpload = 7,
        CompleteUpload = 8,
        Relocate = 9,
        PutInline = 10 // A put that carries its chunk, a replay writes the chunk again in case the segment lost it
    };

    // A chunk that a replay found in the log, the segment may not have it after a power cut
    struct Repair
    {
        uint32_t segment = 0;
        uint64_t offset = 0;    // Of the header
        std::string_view bytes; // Header and payload, they lie in the log that is being read
    };

    // Did a write fail because there was no room for it
    bool is_full(std::error_code problem);

    // Runs a function on the thread of a loop, at once if it is the current one
    void run_on(tsunagi::Loop *target, tsunagi::Loop *current, std::function<void()> function);

    class Engine : public std::enable_shared_from_this<Engine>
    {
    public:
        explicit Engine(Options options);

        // Destructor, stops the thread of the syncs
        ~Engine();

        // Stop the work the store does on its own, a snapshot and the tries of a record that waits for room
        // Nothing of it touches the folder after the call, writers that are still open can finish
        void close();

        Engine(const Engine &) = delete;
        Engine &operator=(const Engine &) = delete;

        // Open the folder and read what is there
        static void open(tsunagi::Loop &loop, Options options, Callback<std::shared_ptr<Engine>> callback);

        const Options &options() const;

        void create_bucket(tsunagi::Loop &loop, std::string name, DoneCallback callback);
        void drop_bucket(tsunagi::Loop &loop, std::string name, DoneCallback callback);
        std::vector<std::string> buckets() const;

        std::expected<ObjectWriter, Error> put(tsunagi::Loop &loop, std::string bucket, std::string key, PutOptions options);
        std::expected<ObjectReader, Error> get(tsunagi::Loop &loop, std::string_view bucket, std::string_view key, std::optional<Range> range);
        std::expected<ObjectInfo, Error> head(std::string_view bucket, std::string_view key) const;
        void remove(tsunagi::Loop &loop, std::string bucket, std::string key, DoneCallback callback);
        std::expected<ListPage, Error> list(std::string_view bucket, std::string_view prefix, std::string_view after, std::size_t limit) const;

        void begin_upload(tsunagi::Loop &loop, std::string bucket, std::string key, PutOptions options, Callback<std::string> callback);
        std::expected<UploadInfo, Error> find_upload(std::string_view upload) const;
        std::vector<UploadInfo> uploads(std::string_view bucket) const;
        std::expected<ObjectWriter, Error> put_part(tsunagi::Loop &loop, std::string upload, uint32_t number);
        void complete_upload(tsunagi::Loop &loop, std::string upload, std::vector<uint32_t> parts, Callback<ObjectInfo> callback);
        void abort_upload(tsunagi::Loop &loop, std::string upload, DoneCallback callback);

        std::expected<std::vector<Change>, Error> changes(uint64_t after, std::size_t limit) const;
        void compact(tsunagi::Loop &loop, double live_below, Callback<CompactResult> callback);
        void snapshot(tsunagi::Loop &loop, DoneCallback callback);
        Stats stats() const;

        // For writers: get room for a chunk in the current segment, share is the part of the reserve that must stay free after it
        void allocate(tsunagi::Loop &loop, uint64_t bytes, uint64_t share, Callback<Allocation> callback);

        // For writers: a chunk is written, the result is what sync_data has to reach
        uint64_t mark_written(uint32_t segment);

        // For writers: wait until written chunks are on the disk
        void sync_data(tsunagi::Loop &loop, uint64_t generation, DoneCallback callback);

        // For writers: make an object or a part visible, after its chunks are on the disk
        void commit_put(tsunagi::Loop &loop, Object object, Callback<ObjectInfo> callback, std::shared_ptr<std::string> inline_chunk = nullptr);
        void commit_part(tsunagi::Loop &loop, std::string upload, uint32_t number, Part part, Callback<ObjectInfo> callback);

        // For leases
        void release(Segment &segment);

    private:
        using Check = std::function<std::optional<Error>()>;

        // Check, write to the log, apply, and answer when the log is on the disk
        // The check, the sequence and the apply happen under one lock, so the log and the memory always agree
        void commit(tsunagi::Loop &loop, RecordType type, std::string payload, Check check, std::function<void()> after_apply, DoneCallback callback,
                    uint64_t inline_bytes = 0);

        // Write a record of the log on a loop, and what came of it: the sync, a try again a little later, or the end of the store
        void write_log(std::shared_ptr<LogWrite> job, tsunagi::Loop &loop);
        void logged(std::shared_ptr<LogWrite> job, tsunagi::Loop &loop, std::error_code problem);
        void retry_log(std::shared_ptr<LogWrite> job, tsunagi::Loop &loop);

        // Change the memory by a record, the log replay uses the same function
        // A record that no store wrote changes nothing and gives false
        bool apply(RecordType type, uint64_t sequence, std::string_view payload);

        void count_chunks(const std::vector<Location> &chunks, int64_t sign, bool upload);

        // Put an object in the memory in place of its old version, or take one out, the segments and the numbers follow
        void place_object(ObjectMap &objects, Object object);
        void drop_object(ObjectMap &objects, ObjectMap::iterator object);

        // Get an object, empty if there is none
        std::expected<std::shared_ptr<const Object>, Error> find_object(std::string_view bucket, std::string_view key) const;

        // Give a reader the segments of its range, false if one of them is gone or ends before its chunk
        bool hold_segments(ReaderCore &reader) const;

        // Get the next objects of one bucket, it is empty at the end
        // The lock is free between two steps, a walk sees every object that is there all the time
        std::vector<std::shared_ptr<const Object>> next_objects(Cursor &cursor) const;

        // Does the disk hold so many bytes more and keep a share of the reserve free
        bool has_room(uint64_t bytes, uint64_t share) const;

        // Forget uploads, then goes on when the log let go of all of them or refused to
        void abort_uploads(tsunagi::Loop &loop, std::vector<std::string> ids, std::function<void()> then);

        // Get the uploads that got no part for too long
        std::vector<std::string> old_uploads() const;
        void remember(ChangeKind kind, uint64_t sequence, const std::string &bucket, const std::string &key);
        void request_log_sync(tsunagi::Loop &loop, uint64_t end, DoneCallback callback);
        void run_data_sync(tsunagi::Loop &loop);
        void run_log_sync(tsunagi::Loop &loop);
        void finish_sync(SyncState &state, tsunagi::Loop &loop, uint64_t reached, bool failed);
        void open_segment(tsunagi::Loop &loop);
        void open_log(tsunagi::Loop &loop, std::function<void(bool)> done);
        bool decode_snapshot(std::string_view bytes);
        bool replay(std::string_view bytes, LogFile &log);

        // Count the records between the last one and this one, the caller holds the lock
        void count_hole(uint64_t sequence);
        void maybe_snapshot();
        void start_snapshot(DoneCallback callback);

        // Run a function on the thread of the keeper, it is dropped when the store was closed
        void on_keeper(std::function<void()> function);

        friend struct OpenTask;
        friend struct CompactTask;
        friend struct SnapshotTask;

        Options options_;
        mutable std::mutex mutex_;

        // Memory of the store
        std::map<std::string, ObjectMap, std::less<>> buckets_;
        std::map<std::string, Upload, std::less<>> uploads_;
        std::deque<Change> changes_;
        std::size_t changes_bytes_ = 0; // What the names in them take
        uint64_t object_count_ = 0;
        uint64_t object_bytes_ = 0;
        uint64_t sequence_ = 0;
        uint64_t snapshot_sequence_ = 0;
        uint64_t unread_records_ = 0; // Behind a broken record of a log, or missing between two logs
        uint64_t unread_before_ = 0;  // Of them, those the log before told

        // Files
        std::map<uint32_t, std::shared_ptr<Segment>> segments_;
        std::shared_ptr<Segment> current_;
        bool opening_segment_ = false;
        std::vector<std::pair<tsunagi::Loop *, std::function<void(bool)>>> room_waiters_; // Writers that wait for a new segment
        uint32_t next_segment_ = 1;
        std::vector<std::shared_ptr<LogFile>> logs_;
        std::shared_ptr<LogFile> log_;
        uint64_t next_log_ = 1;
        std::set<std::shared_ptr<LogFile>> dirty_logs_;
        uint64_t log_position_ = 0; // Bytes of all records ever written, a record is known by its place here
        uint64_t changes_floor_ = 0; // Changes before this aren't kept
        bool compacting_ = false;
        bool broken_ = false; // A write to the log failed for good, memory and disk may differ, so nothing more is written
        int stalled_ = 0;     // Records of the log that failed and wait to be written again, nothing new is taken meanwhile
        std::set<std::shared_ptr<LogWrite>> log_retries_;
        bool replaying_ = false;
        std::vector<Repair> repairs_; // Filled by the replay of a log, the open writes them before it goes on
        uint64_t log_since_snapshot_ = 0;
        bool snapshotting_ = false;
        std::chrono::steady_clock::time_point next_snapshot_; // After one that failed the next one waits
        std::unique_ptr<tsunagi::fs::File> root_folder_;
        std::unique_ptr<tsunagi::fs::File> data_folder_;
        std::unique_ptr<tsunagi::fs::File> log_folder_;

        // Rounds of fsync run on a loop of their own, a loop of a caller can stop turning when its own work is done
        // and a round that it started would then never answer the waiters of the other loops
        std::unique_ptr<Worker> syncer_;

        // Snapshots run on another one: a commit starts them, and neither its caller nor the fsyncs wait for all the objects
        // A record of the log that waits for room is tried again there too
        // It is empty once the store was closed
        std::unique_ptr<Worker> keeper_;

        // Durability
        uint64_t written_generation_ = 0;
        std::set<uint32_t> dirty_segments_;
        SyncState data_sync_;
        std::map<uint64_t, uint64_t> log_writes_; // Writes in the air, start to end, the log is only durable up to the first gap
        uint64_t log_written_ = 0;                // Everything before this reached the file
        SyncState log_sync_;
    };

    struct WriterCore : std::enable_shared_from_this<WriterCore>
    {
        std::shared_ptr<Engine> engine;
        tsunagi::Loop *loop = nullptr;
        bool dropped = false;
        bool busy = false;
        bool finished = false;

        std::string bucket;
        std::string key;
        PutOptions options;
        std::string upload; // A part when this is set
        uint32_t number = 0;

        std::unique_ptr<tsunagi::fs::File> file; // Of the chunk that is on its way to the disk
        std::shared_ptr<std::string> chunk; // Room for the header first, then the bytes
        std::shared_ptr<std::string> inline_chunk; // The only chunk of a small object, with its header
        std::vector<Location> chunks;
        std::vector<std::shared_ptr<Lease>> leases;
        Sha256 hash;
        uint64_t size = 0;
        uint64_t generation = 0; // Of the last written chunk

        void write(std::string_view bytes, DoneCallback callback);
        void finish(Callback<ObjectInfo> callback);
        void flush(std::function<void(std::optional<Error>)> done);
    };

    struct ReaderCore : std::enable_shared_from_this<ReaderCore>
    {
        using Bytes = std::shared_ptr<std::string>;

        tsunagi::Loop *loop = nullptr;
        bool dropped = false;
        bool busy = false;

        std::shared_ptr<const Object> object;
        std::map<uint32_t, std::shared_ptr<Segment>> segments; // Of the range
        uint64_t position = 0;
        uint64_t end = 0;
        std::size_t index = 0; // The chunk of the position
        uint64_t start = 0;    // Its offset in the object

        std::unique_ptr<tsunagi::fs::File> file; // Of the read that is running

        Bytes cache;             // Bytes of that chunk, empty when the range needs none of them anymore
        uint64_t cache_from = 0; // Their offset in the chunk

        void read(std::span<char> buffer, Callback<std::size_t> callback);

        // Fill the cache with the whole chunk, or with the blocks that hold a part of it
        void load(std::function<void(std::optional<Error>)> done);
        void load_chunk(std::function<void(std::optional<Error>)> done);
        void load_blocks(uint64_t from, uint64_t to, std::function<void(std::optional<Error>)> done);

        // Read bytes of the current chunk or behind it, it is empty when the segment ends before them
        void fetch(uint64_t from, std::size_t size, Callback<Bytes> done);
    };
} // namespace kura::detail
