#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tsunagi
{
    class Loop;
} // namespace tsunagi

namespace kura
{
    namespace detail
    {
        class Engine;
        struct WriterCore;
        struct ReaderCore;
    } // namespace detail

    enum class Error
    {
        NotFound,
        BucketNotFound,
        BucketExists,
        BucketNotEmpty,
        InvalidName,
        InvalidRange,
        TooLarge,
        UploadNotFound,
        InvalidPart,
        TooOld,  // The changes were dropped, a replica has to copy everything again
        Corrupt, // The bytes on the disk don't match their checksum
        Io,
        Finished, // The writer was already used up
        Busy      // The last call of this writer or reader didn't finish yet
    };

    template <typename Value>
    using Callback = std::function<void(std::expected<Value, Error>)>;

    using DoneCallback = Callback<void>;

    // Get the name of an error, for logs
    const char *describe(Error error);

    struct Options
    {
        std::string path; // A folder that only this store uses
        std::size_t chunk_size = 1024 * 1024; // Bytes in memory for every open writer
        uint64_t segment_size = 1024ull * 1024 * 1024;
        uint64_t max_object_size = 64ull * 1024 * 1024 * 1024;
        uint64_t snapshot_after = 64ull * 1024 * 1024; // Log bytes before a snapshot replaces the log
        std::size_t kept_changes = 100000; // Changes that a replica can ask for
        bool sync = true; // Only tests turn this off, a crash would lose acknowledged writes
    };

    struct PutOptions
    {
        std::string content_type = "application/octet-stream";
        std::map<std::string, std::string> metadata;
    };

    struct ObjectInfo
    {
        std::string bucket;
        std::string key;
        uint64_t size = 0;
        std::string etag; // SHA-256 of the bytes, a multipart object gets the hash of its part hashes and the part count
        std::string content_type;
        std::map<std::string, std::string> metadata;
        int64_t created_ms = 0;
        uint64_t sequence = 0; // The change that wrote it, it only grows
    };

    struct Range
    {
        uint64_t offset = 0;
        uint64_t length = 0;
    };

    struct ListPage
    {
        std::vector<ObjectInfo> objects;
        std::optional<std::string> next; // Pass this as after to get the next page
    };

    enum class ChangeKind
    {
        CreateBucket,
        DropBucket,
        Put,
        Delete
    };

    // One step of the history, a replica replays these in order and fetches the bytes of a put with get()
    struct Change
    {
        uint64_t sequence = 0;
        ChangeKind kind = ChangeKind::Put;
        std::string bucket;
        std::string key;
    };

    struct CompactResult
    {
        uint32_t segments = 0;
        uint64_t freed_bytes = 0;
    };

    struct Stats
    {
        uint64_t buckets = 0;
        uint64_t objects = 0;
        uint64_t bytes = 0;      // What the objects hold
        uint64_t disk_bytes = 0; // What the segments take, compaction brings it closer to bytes
        uint32_t segments = 0;
        uint32_t uploads = 0;
        uint64_t sequence = 0;
    };

    // Takes the bytes of an object in pieces, nothing is visible until finish()
    // It belongs to the loop it was made for, callbacks run on that loop and one call runs at a time
    // A writer that is dropped stops, no callback comes after that and its bytes become garbage that compaction takes back
    class ObjectWriter
    {
    public:
        ObjectWriter(ObjectWriter &&other) noexcept;
        ObjectWriter &operator=(ObjectWriter &&other) noexcept;

        // Destructor
        ~ObjectWriter();

        // Add bytes, they must stay alive until the callback
        void write(std::string_view bytes, DoneCallback callback);

        // Make the object visible, the callback comes when it is on the disk
        void finish(Callback<ObjectInfo> callback);

    private:
        friend class detail::Engine;

        explicit ObjectWriter(std::shared_ptr<detail::WriterCore> core);

        std::shared_ptr<detail::WriterCore> core_;
    };

    // Gives the bytes of an object in pieces, it keeps working even if the object is deleted meanwhile
    // It belongs to the loop it was made for, like a writer
    class ObjectReader
    {
    public:
        ObjectReader(ObjectReader &&other) noexcept;
        ObjectReader &operator=(ObjectReader &&other) noexcept;

        // Destructor
        ~ObjectReader();

        // Get what is being read
        const ObjectInfo &info() const;

        // Get the bytes that are still to come
        uint64_t remaining() const;

        // Fill the buffer, zero means the end, the buffer must stay alive until the callback
        void read(std::span<char> buffer, Callback<std::size_t> callback);

    private:
        friend class detail::Engine;

        explicit ObjectReader(std::shared_ptr<detail::ReaderCore> core);

        std::shared_ptr<detail::ReaderCore> core_;
    };

    // An object store on one disk, the disk work runs on the Tsunagi loop that each call names
    // Every function can be called from any thread, with the loop of that thread, callbacks run on that loop
    class Store
    {
    public:
        // Open the store in the folder of the options, a store that crashed comes back to its last finished write
        static void open(tsunagi::Loop &loop, Options options, Callback<std::shared_ptr<Store>> callback);

        // Destructor
        ~Store();

        Store(const Store &) = delete;
        Store &operator=(const Store &) = delete;

        // Create a bucket, names use 3 to 63 small letters, digits, dots and dashes
        void create_bucket(tsunagi::Loop &loop, std::string_view name, DoneCallback callback);

        // Drop a bucket that has no objects
        void drop_bucket(tsunagi::Loop &loop, std::string_view name, DoneCallback callback);

        // Get the names of the buckets
        std::vector<std::string> buckets() const;

        // Start writing an object, keys have 1 to 1024 bytes
        std::expected<ObjectWriter, Error> put(tsunagi::Loop &loop, std::string_view bucket, std::string_view key, PutOptions options = {});

        // Write an object that is already in memory
        void put_bytes(tsunagi::Loop &loop, std::string_view bucket, std::string_view key, std::string bytes, PutOptions options, Callback<ObjectInfo> callback);

        // Start reading an object, or a part of it
        std::expected<ObjectReader, Error> get(tsunagi::Loop &loop, std::string_view bucket, std::string_view key, std::optional<Range> range = std::nullopt) const;

        // Get what is known about an object
        std::expected<ObjectInfo, Error> head(std::string_view bucket, std::string_view key) const;

        // Delete an object
        void remove(tsunagi::Loop &loop, std::string_view bucket, std::string_view key, DoneCallback callback);

        // Get the objects that start with a prefix, in the order of their keys
        std::expected<ListPage, Error> list(std::string_view bucket, std::string_view prefix = {}, std::string_view after = {}, std::size_t limit = 1000) const;

        // Start an upload in parts, every part can come from another request
        void begin_upload(tsunagi::Loop &loop, std::string_view bucket, std::string_view key, PutOptions options, Callback<std::string> callback);

        // Start writing a part, a number that comes again replaces the old part
        std::expected<ObjectWriter, Error> put_part(tsunagi::Loop &loop, std::string_view upload, uint32_t number);

        // Join the parts in this order into one object, no byte is copied
        void complete_upload(tsunagi::Loop &loop, std::string_view upload, std::vector<uint32_t> parts, Callback<ObjectInfo> callback);

        // Forget an upload and its parts
        void abort_upload(tsunagi::Loop &loop, std::string_view upload, DoneCallback callback);

        // Get the changes after a sequence, a replica follows these
        std::expected<std::vector<Change>, Error> changes(uint64_t after, std::size_t limit = 1000) const;

        // Rewrite segments that are mostly garbage, everything else keeps running meanwhile
        void compact(tsunagi::Loop &loop, double live_below, Callback<CompactResult> callback);

        // Replace the log with a snapshot, so the next start reads less
        void snapshot(tsunagi::Loop &loop, DoneCallback callback);

        // Get numbers for a panel
        Stats stats() const;

    private:
        explicit Store(std::shared_ptr<detail::Engine> engine);

        std::shared_ptr<detail::Engine> engine_;
    };
} // namespace kura
