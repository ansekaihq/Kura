#pragma once

#include "checksum.hpp"
#include "kura/store.hpp"

#include "tsunagi/core/loop.hpp"
#include "tsunagi/core/timer.hpp"
#include "tsunagi/fs/file.hpp"

#include <array>
#include <atomic>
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
#include <thread>
#include <vector>

namespace kura::detail
{
    // Tests make this many fsyncs of files fail, like a disk that lost the pages it held; the store itself never sets it
    inline std::atomic<int> failing_syncs{0};

    // Magic, length and checksum before the bytes of every chunk
    inline constexpr std::size_t kChunkHeader = 12;

    // An object of one chunk up to this size also travels inside its log record
    // Its answer then waits for one fsync of the log instead of the segment and then the log
    inline constexpr std::size_t kInlineLimit = 64 * 1024;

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

    struct Object
    {
        ObjectInfo info;
        std::vector<Location> chunks;
    };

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
    };

    // A record on its way to the log; one that failed, like on a full disk, is written again at the same place
    struct LogWrite
    {
        std::shared_ptr<tsunagi::fs::File> file;
        std::shared_ptr<std::string> record;
        std::shared_ptr<LogFile> log;
        uint64_t file_offset = 0;
        uint64_t start = 0;
        uint64_t end = 0;
        tsunagi::Loop *loop = nullptr;
        DoneCallback callback;
        int tries = 0;
        std::unique_ptr<tsunagi::Timer> timer;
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
        uint64_t offset = 0; // Of the header
        std::string bytes;   // Header and payload
    };

    // Moves one chunk of an object to its new place
    struct Relocation
    {
        std::string bucket;
        std::string key;
        uint64_t sequence = 0; // Of the object, a newer version is left alone
        uint32_t index = 0;
        Location from;
        Location to;
    };

    // Runs a function on the thread of a loop, at once if it is the current one
    void run_on(tsunagi::Loop *target, tsunagi::Loop *current, std::function<void()> function);

    class Engine : public std::enable_shared_from_this<Engine>
    {
    public:
        explicit Engine(Options options);

        // Destructor, stops the thread of the syncs
        ~Engine();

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
        std::expected<ObjectWriter, Error> put_part(tsunagi::Loop &loop, std::string upload, uint32_t number);
        void complete_upload(tsunagi::Loop &loop, std::string upload, std::vector<uint32_t> parts, Callback<ObjectInfo> callback);
        void abort_upload(tsunagi::Loop &loop, std::string upload, DoneCallback callback);

        std::expected<std::vector<Change>, Error> changes(uint64_t after, std::size_t limit) const;
        void compact(tsunagi::Loop &loop, double live_below, Callback<CompactResult> callback);
        void snapshot(tsunagi::Loop &loop, DoneCallback callback);
        Stats stats() const;

        // For writers: get room for a chunk in the current segment
        void allocate(tsunagi::Loop &loop, uint64_t bytes, Callback<Allocation> callback);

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

        // Write a record of the log, and what came of it: the sync, a try again a little later, or the end of the store
        void write_log(std::shared_ptr<LogWrite> job);
        void logged(std::shared_ptr<LogWrite> job, bool written);

        // Change the memory by a record, the log replay uses the same function
        void apply(RecordType type, uint64_t sequence, std::string_view payload);

        void count_chunks(const std::vector<Location> &chunks, int64_t sign, bool upload);
        void put_object(Object object, uint64_t sequence);
        void remember(ChangeKind kind, uint64_t sequence, const std::string &bucket, const std::string &key);
        void request_log_sync(tsunagi::Loop &loop, uint64_t end, DoneCallback callback);
        void run_data_sync(tsunagi::Loop &loop);
        void run_log_sync(tsunagi::Loop &loop);
        void finish_sync(SyncState &state, tsunagi::Loop &loop, uint64_t reached, bool failed);
        void open_segment(tsunagi::Loop &loop);
        void open_log(tsunagi::Loop &loop, std::function<void(bool)> done);
        std::string encode_snapshot() const;
        bool decode_snapshot(std::string_view bytes);
        void replay(std::string_view bytes, LogFile &log);
        void maybe_snapshot(tsunagi::Loop &loop);

        friend struct OpenTask;
        friend struct CompactTask;

        // Pick the segments to compact, the caller holds the lock
        void choose(CompactTask &task, double live_below);

        Options options_;
        mutable std::mutex mutex_;

        // Memory of the store
        std::map<std::string, std::map<std::string, Object, std::less<>>, std::less<>> buckets_;
        std::map<std::string, Upload, std::less<>> uploads_;
        std::deque<Change> changes_;
        uint64_t sequence_ = 0;
        uint64_t snapshot_sequence_ = 0;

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
        std::vector<Repair> repairs_; // Filled by a replay, the open writes them before anything else
        uint64_t log_since_snapshot_ = 0;
        bool snapshotting_ = false;
        std::unique_ptr<tsunagi::fs::File> root_folder_;
        std::unique_ptr<tsunagi::fs::File> data_folder_;
        std::unique_ptr<tsunagi::fs::File> log_folder_;

        // Rounds of fsync run on a loop of their own, a loop of a caller can stop turning when its own work is done
        // and a round that it started would then never answer the waiters of the other loops
        tsunagi::Loop *sync_loop_ = nullptr;
        std::thread sync_thread_;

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
        std::shared_ptr<Engine> engine;
        tsunagi::Loop *loop = nullptr;
        bool dropped = false;
        bool busy = false;

        ObjectInfo info;
        std::vector<Location> chunks;
        std::vector<uint64_t> starts; // Offset of every chunk in the object
        std::vector<std::shared_ptr<Segment>> segments;
        uint64_t position = 0;
        uint64_t end = 0;

        std::shared_ptr<std::string> cache; // The last chunk that was read
        std::size_t cached = SIZE_MAX;

        void read(std::span<char> buffer, Callback<std::size_t> callback);
    };
} // namespace kura::detail
