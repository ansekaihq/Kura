#include "engine.hpp"

#include "encoding.hpp"

#include "tsunagi/core/timer.hpp"

#include <sys/statvfs.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <random>
#include <set>
#include <utility>

/**
 * Usings
 */
using kura::Callback;
using kura::Change;
using kura::ChangeKind;
using kura::CompactResult;
using kura::DoneCallback;
using kura::Error;
using kura::ListPage;
using kura::ObjectInfo;
using kura::Options;
using kura::PutOptions;
using kura::Stats;
using kura::UploadInfo;
using kura::detail::Allocation;
using kura::detail::Cursor;
using kura::detail::Decoder;
using kura::detail::Encoder;
using kura::detail::Engine;
using kura::detail::Lease;
using kura::detail::Location;
using kura::detail::LogFile;
using kura::detail::LogWrite;
using kura::detail::Object;
using kura::detail::ObjectMap;
using kura::detail::Part;
using kura::detail::RecordType;
using kura::detail::Segment;
using kura::detail::SyncState;
using kura::detail::SyncWaiter;
using kura::detail::Upload;
using kura::detail::Worker;
using tsunagi::fs::File;
using tsunagi::fs::IoResult;

/**
 * Constants
 */
constexpr uint32_t kSnapshotMagic = 0x53484b4b; // KKHS
constexpr uint32_t kSnapshotVersion = 1;
constexpr std::size_t kSnapshotHeader = 32;          // Everything before the first bucket
constexpr std::size_t kSnapshotPiece = 1024 * 1024;  // A snapshot goes to the disk in pieces of about this size
constexpr std::size_t kRecordHeader = 8;  // Length and checksum
constexpr std::size_t kRecordPrefix = 9;  // Type and sequence, the checksum covers them
constexpr uint64_t kMostMissing = 1 << 20; // Changes a broken place of a log can hide, a number further away is no record
constexpr std::size_t kMaxKeySize = 1024;
constexpr std::size_t kMaxMetadataSize = 2048;
constexpr uint32_t kMaxPartNumber = 10000;
constexpr std::size_t kMaxPage = 10000;                    // Of a list and of the changes, one call never holds the lock for more
constexpr std::size_t kMaxChangeBytes = 32 * 1024 * 1024;  // Names in the kept changes
constexpr std::chrono::seconds kLogRetryEvery(1);
constexpr std::chrono::seconds kSnapshotRetryAfter(60);

// A step of a walk over the objects ends after so many of them or of their chunks
constexpr std::size_t kStepObjects = 256;
constexpr std::size_t kStepChunks = 16 * 1024;

// Compaction points the objects to their copies after so many of them, one record of the log holds these
constexpr std::size_t kBatchMoves = 1024;
constexpr uint64_t kBatchBytes = 32 * 1024 * 1024;

// How much of the reserve must stay free: records of new objects may use half of it, a snapshot and a compaction three quarters,
// and deletes all of it, they are what gives room back
constexpr uint64_t kRecordShare = 2;
constexpr uint64_t kKeeperShare = 4;
constexpr uint64_t kSmallDiskShare = 20; // A small disk keeps a twentieth of itself instead of the whole reserve

namespace
{
    std::unexpected<Error> fail(Error error)
    {
        return std::unexpected(error);
    }

    int64_t now_ms()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    // Whole records in what is left of a log. A place that may be one has a length that fits, a type there is and a number that comes soon after
    // the last one, only then its checksum is worth the reading
    uint64_t records_behind(std::string_view bytes, uint64_t last)
    {
        uint64_t found = 0;
        std::size_t position = 0;

        while (bytes.size() - position >= kRecordHeader + kRecordPrefix)
        {
            Decoder in(bytes.substr(position, kRecordHeader + kRecordPrefix));
            uint32_t length = in.u32();
            uint32_t crc = in.u32();
            uint8_t type = in.u8();
            uint64_t sequence = in.u64();
            bool fits = length >= kRecordPrefix && length <= bytes.size() - position - kRecordHeader && type >= static_cast<uint8_t>(RecordType::CreateBucket) &&
                        type <= static_cast<uint8_t>(RecordType::PutInline) && sequence > last && sequence - last <= kMostMissing;

            if (fits && kura::detail::crc32c(bytes.substr(position + kRecordHeader, length)) == crc)
            {
                found++;
                last = sequence;
                position += kRecordHeader + length;
                continue;
            }

            position++;
        }

        return found;
    }

    std::string hex_name(uint64_t number, int digits, const char *suffix)
    {
        char name[32];
        std::snprintf(name, sizeof(name), "%0*llx%s", digits, static_cast<unsigned long long>(number), suffix);
        return name;
    }

    bool valid_bucket(std::string_view name)
    {
        if (name.size() < 3 || name.size() > 63 || name.front() == '.' || name.front() == '-' || name.back() == '.' || name.back() == '-')
        {
            return false;
        }

        return std::ranges::all_of(name, [](char letter) { return (letter >= 'a' && letter <= 'z') || (letter >= '0' && letter <= '9') || letter == '.' || letter == '-'; });
    }

    bool valid_key(std::string_view key)
    {
        return !key.empty() && key.size() <= kMaxKeySize && key.find('\0') == std::string_view::npos;
    }

    bool valid_options(const PutOptions &options)
    {
        std::size_t size = options.content_type.size();

        for (const auto &[name, value] : options.metadata)
        {
            size += name.size() + value.size();
        }

        return size <= kMaxMetadataSize;
    }

    void encode_options(Encoder &out, const PutOptions &options)
    {
        out.text(options.content_type);
        out.u32(static_cast<uint32_t>(options.metadata.size()));

        for (const auto &[name, value] : options.metadata)
        {
            out.text(name);
            out.text(value);
        }
    }

    PutOptions decode_options(Decoder &in)
    {
        PutOptions options;

        options.content_type = in.text();

        for (uint32_t count = in.u32(); count > 0 && in.ok(); count--)
        {
            std::string name = in.text();
            options.metadata[name] = in.text();
        }

        return options;
    }

    void encode_chunks(Encoder &out, const std::vector<Location> &chunks)
    {
        out.u32(static_cast<uint32_t>(chunks.size()));

        for (const Location &chunk : chunks)
        {
            out.u32(chunk.segment);
            out.u64(chunk.offset);
            out.u32(chunk.length);
            out.u32(chunk.crc);
        }
    }

    // Could a store have given these places out, a wrong one would point before its segment or past the last number of one
    bool valid_chunks(const std::vector<Location> &chunks)
    {
        return std::ranges::all_of(chunks, [](const Location &chunk)
        {
            return chunk.segment != UINT32_MAX && chunk.length > 0 && chunk.offset >= kura::detail::kChunkHeader &&
                   chunk.offset <= static_cast<uint64_t>(INT64_MAX) - chunk.length;
        });
    }

    std::vector<Location> decode_chunks(Decoder &in)
    {
        std::vector<Location> chunks;

        for (uint32_t count = in.u32(); count > 0 && in.ok(); count--)
        {
            Location chunk;

            chunk.segment = in.u32();
            chunk.offset = in.u64();
            chunk.length = in.u32();
            chunk.crc = in.u32();
            chunks.push_back(chunk);
        }

        return chunks;
    }

    // Everything but the sequence, the record carries that
    void encode_object(Encoder &out, const Object &object)
    {
        out.text(object.info.bucket);
        out.text(object.info.key);
        out.u64(object.info.size);
        out.text(object.info.etag);
        encode_options(out, {object.info.content_type, object.info.metadata});
        out.u64(static_cast<uint64_t>(object.info.created_ms));
        encode_chunks(out, object.chunks);
    }

    Object decode_object(Decoder &in)
    {
        Object object;

        object.info.bucket = in.text();
        object.info.key = in.text();
        object.info.size = in.u64();
        object.info.etag = in.text();

        PutOptions options = decode_options(in);

        object.info.content_type = std::move(options.content_type);
        object.info.metadata = std::move(options.metadata);
        object.info.created_ms = static_cast<int64_t>(in.u64());
        object.chunks = decode_chunks(in);

        return object;
    }

    void encode_part(Encoder &out, const Part &part)
    {
        out.u64(part.size);
        out.text(std::string_view(reinterpret_cast<const char *>(part.hash.data()), part.hash.size()));
        encode_chunks(out, part.chunks);
    }

    Part decode_part(Decoder &in)
    {
        Part part;

        part.size = in.u64();

        std::string hash = in.text();

        if (hash.size() == part.hash.size())
        {
            std::copy(hash.begin(), hash.end(), part.hash.begin());
        }

        part.chunks = decode_chunks(in);

        return part;
    }

    UploadInfo info_of(const std::string &id, const Upload &upload)
    {
        return {id, upload.bucket, upload.key, static_cast<uint32_t>(upload.parts.size()), upload.bytes};
    }

    // Get the etag of an object made of parts
    std::string etag_of(const Upload &upload, const std::vector<uint32_t> &numbers)
    {
        kura::detail::Sha256 hash;

        for (uint32_t number : numbers)
        {
            const Part &part = upload.parts.at(number);

            hash.update(std::string_view(reinterpret_cast<const char *>(part.hash.data()), part.hash.size()));
        }

        auto digest = hash.finish();

        return kura::detail::to_hex(digest.data(), digest.size()) + "-" + std::to_string(numbers.size());
    }

    // Does a record make the store hold more
    bool grows(RecordType type)
    {
        return type == RecordType::CreateBucket || type == RecordType::Put || type == RecordType::PutInline || type == RecordType::BeginUpload ||
               type == RecordType::PutPart;
    }

    // Get what a record counts toward the next snapshot
    uint64_t weight_of(uint64_t record_bytes, uint64_t inline_bytes)
    {
        return record_bytes - inline_bytes + inline_bytes / kura::detail::kInlineWeight;
    }

    // Length, checksum, type, sequence, payload, a torn write fails the checksum and the replay stops there
    std::string frame(RecordType type, uint64_t sequence, std::string_view payload)
    {
        Encoder body;

        body.u8(static_cast<uint8_t>(type));
        body.u64(sequence);
        body.bytes().append(payload);

        Encoder record;

        record.u32(static_cast<uint32_t>(body.bytes().size()));
        record.u32(kura::detail::crc32c(body.bytes()));
        record.bytes().append(body.bytes());

        return std::move(record.bytes());
    }

    std::string random_id()
    {
        std::random_device device;
        std::array<uint8_t, 16> bytes{};

        for (uint8_t &byte : bytes)
        {
            byte = static_cast<uint8_t>(device());
        }

        return kura::detail::to_hex(bytes.data(), bytes.size());
    }

    // Sync a set of FDs on a loop, the callback says if all of them worked
    void sync_all(tsunagi::Loop &loop, std::vector<int> fds, std::function<void(bool)> done)
    {
        if (fds.empty())
        {
            done(true);
            return;
        }

        struct Round
        {
            std::size_t left;
            bool ok = true;
            std::vector<std::unique_ptr<File>> files;
            std::function<void(bool)> done;
        };

        auto round = std::make_shared<Round>();

        round->left = fds.size();
        round->done = std::move(done);

        for (int fd : fds)
        {
            round->files.push_back(std::make_unique<File>(loop, fd, false));
        }

        // The callbacks point to the round, which keeps the files that run them alive
        for (auto &file : round->files)
        {
            file->sync([round](tsunagi::fs::DoneResult result)
            {
                bool failed = kura::detail::failing_syncs.load() > 0 && kura::detail::failing_syncs.fetch_sub(1) > 0;

                round->ok = round->ok && result.has_value() && !failed;

                if (--round->left == 0)
                {
                    auto finished = std::move(round->done);
                    bool ok = round->ok;

                    finished(ok);
                }
            });
        }
    }

    void sync_folder(tsunagi::Loop &loop, const File &folder, std::function<void(bool)> done)
    {
        auto file = std::make_shared<File>(loop, folder.fd(), false);

        file->sync([file, done](tsunagi::fs::DoneResult result) { done(result.has_value()); }, false);
    }
} // namespace

/**
 * Did a write fail because there was no room
 */
bool kura::detail::is_full(std::error_code problem)
{
    return problem.value() == ENOSPC || problem.value() == EDQUOT || problem.value() == EFBIG;
}

/**
 * Run a function on the thread of a loop
 */
void kura::detail::run_on(tsunagi::Loop *target, tsunagi::Loop *current, std::function<void()> function)
{
    if (target == current)
    {
        function();
        return;
    }

    target->post(std::move(function));
}

Lease::~Lease()
{
    engine->release(*segment);
}

Engine::Engine(Options options) : options_(std::move(options)), syncer_(std::make_unique<Worker>()), keeper_(std::make_unique<Worker>())
{
}

Engine::~Engine() = default;

/**
 * Stop the work the store does on its own
 */
void Engine::close()
{
    std::unique_ptr<Worker> keeper;
    std::set<std::shared_ptr<LogWrite>> waiting;

    {
        std::scoped_lock lock(mutex_);

        keeper = std::move(keeper_);
        waiting = std::exchange(log_retries_, {});

        // A record that waits for room is given up: written later, it could reach a log that another store has read already
        broken_ = broken_ || !waiting.empty();
    }

    if (!keeper)
    {
        return;
    }

    // The timers go on their own thread, and what is in the kernel ends before the keeper is gone
    // It waits outside of the lock, what the keeper finishes meanwhile needs it
    keeper->loop().post([waiting]
    {
        for (const auto &job : waiting)
        {
            job->timer.reset();
        }
    });
    keeper.reset();

    if (waiting.empty())
    {
        return;
    }

    finish_sync(log_sync_, syncer_->loop(), 0, true);

    for (const auto &job : waiting)
    {
        bool late = false;

        {
            std::scoped_lock lock(mutex_);

            late = std::exchange(job->answered, true);
        }

        if (!late)
        {
            job->loop->post([callback = std::move(job->callback)] { callback(fail(Error::Io)); });
        }
    }
}

/**
 * Run a function on the thread of the keeper
 */
void Engine::on_keeper(std::function<void()> function)
{
    std::scoped_lock lock(mutex_);

    if (keeper_)
    {
        keeper_->loop().post(std::move(function));
    }
}

/**
 * Does the disk hold so many bytes more
 */
bool Engine::has_room(uint64_t bytes, uint64_t share) const
{
    struct statvfs disk = {};
    uint64_t reserve = options_.keep_free;
    int64_t told = kura::detail::room_of_disk.load();
    uint64_t room = static_cast<uint64_t>(std::max<int64_t>(told, 0));

    if (told < 0)
    {
        // A disk that can't be asked isn't refused, the write tells
        if (::fstatvfs(root_folder_->fd(), &disk) != 0 || disk.f_blocks == 0)
        {
            return true;
        }

        room = static_cast<uint64_t>(disk.f_bavail) * disk.f_frsize;
        reserve = std::min(reserve, static_cast<uint64_t>(disk.f_blocks) * disk.f_frsize / kSmallDiskShare);
    }

    reserve /= share;

    return room >= reserve && room - reserve >= bytes;
}

const Options &Engine::options() const
{
    return options_;
}

/**
 * For leases
 */
void Engine::release(Segment &segment)
{
    std::scoped_lock lock(mutex_);

    segment.leases--;
}

/**
 * Count the bytes that point into segments
 */
void Engine::count_chunks(const std::vector<Location> &chunks, int64_t sign, bool upload)
{
    for (const Location &chunk : chunks)
    {
        // A number the log still names is never given to a new segment, even when compaction removed its file: a repair of the replay
        // would write the old bytes over the new ones
        if (sign > 0)
        {
            next_segment_ = std::max(next_segment_, chunk.segment + 1);
        }

        auto segment = segments_.find(chunk.segment);

        if (segment == segments_.end())
        {
            continue;
        }

        segment->second->live += static_cast<uint64_t>(sign * static_cast<int64_t>(chunk_space(chunk.length)));

        if (upload)
        {
            segment->second->upload_refs += static_cast<uint32_t>(sign);
        }
    }
}

/**
 * Keep a change for replicas
 */
void Engine::remember(ChangeKind kind, uint64_t sequence, const std::string &bucket, const std::string &key)
{
    changes_.push_back({sequence, kind, bucket, key});
    changes_bytes_ += bucket.size() + key.size();

    while (changes_.size() > options_.kept_changes || changes_bytes_ > kMaxChangeBytes)
    {
        const Change &oldest = changes_.front();

        changes_floor_ = oldest.sequence;
        changes_bytes_ -= oldest.bucket.size() + oldest.key.size();
        changes_.pop_front();
    }
}

/**
 * Put an object in the memory in place of its old version
 */
void Engine::place_object(ObjectMap &objects, Object object)
{
    auto placed = std::make_shared<const Object>(std::move(object));

    count_chunks(placed->chunks, 1, false);

    if (auto old = objects.find(placed->info.key); old != objects.end())
    {
        drop_object(objects, old);
    }

    object_count_++;
    object_bytes_ += placed->info.size;
    objects.emplace(placed->info.key, placed);
}

/**
 * Take an object out of the memory, its bytes become garbage
 */
void Engine::drop_object(ObjectMap &objects, ObjectMap::iterator object)
{
    count_chunks(object->second->chunks, -1, false);
    object_count_--;
    object_bytes_ -= object->second->info.size;
    objects.erase(object);
}

/**
 * Change the memory by a record
 *
 * A snapshot is written while the store goes on, so a replay can meet a record whose change the snapshot already holds: applied once
 * more it must end in the same memory, and tell a replica of the change even when nothing is left to do
 */
bool Engine::apply(RecordType type, uint64_t sequence, std::string_view payload)
{
    Decoder in(payload);

    switch (type)
    {
    case RecordType::CreateBucket:
    {
        std::string name = in.text();

        if (!in.ok())
        {
            return false;
        }

        buckets_[name];
        remember(ChangeKind::CreateBucket, sequence, name, "");
        return true;
    }
    case RecordType::DropBucket:
    {
        std::string name = in.text();

        if (!in.ok())
        {
            return false;
        }

        if (auto bucket = buckets_.find(name); bucket != buckets_.end())
        {
            // Only a snapshot that saw a later bucket of this name has objects here, their own records come after this one
            while (!bucket->second.empty())
            {
                drop_object(bucket->second, bucket->second.begin());
            }

            buckets_.erase(bucket);
        }

        remember(ChangeKind::DropBucket, sequence, name, "");
        return true;
    }
    case RecordType::Put:
    case RecordType::PutInline:
    {
        Object object = decode_object(in);
        std::string_view chunk = type == RecordType::PutInline ? in.view() : std::string_view();

        if (!in.ok() || !valid_chunks(object.chunks))
        {
            return false;
        }

        if (replaying_ && object.chunks.size() == 1 && chunk.size() == object.chunks.front().length + kChunkHeader)
        {
            repairs_.push_back({object.chunks.front().segment, object.chunks.front().offset - kChunkHeader, chunk});
        }

        if (auto bucket = buckets_.find(object.info.bucket); bucket != buckets_.end())
        {
            object.info.sequence = sequence;
            remember(ChangeKind::Put, sequence, object.info.bucket, object.info.key);
            place_object(bucket->second, std::move(object));
        }

        return true;
    }
    case RecordType::Delete:
    {
        std::string bucket_name = in.text();
        std::string key = in.text();

        if (!in.ok())
        {
            return false;
        }

        if (auto bucket = buckets_.find(bucket_name); bucket != buckets_.end())
        {
            if (auto old = bucket->second.find(key); old != bucket->second.end())
            {
                drop_object(bucket->second, old);
            }

            remember(ChangeKind::Delete, sequence, bucket_name, key);
        }

        return true;
    }
    case RecordType::BeginUpload:
    {
        std::string id = in.text();
        Upload upload;

        upload.bucket = in.text();
        upload.key = in.text();
        upload.options = decode_options(in);
        upload.used = std::chrono::steady_clock::now();

        if (!in.ok())
        {
            return false;
        }

        // The snapshot can hold this upload with parts already, their records come after this one
        if (auto old = uploads_.find(id); old != uploads_.end())
        {
            for (const auto &[number, part] : old->second.parts)
            {
                count_chunks(part.chunks, -1, true);
            }
        }

        uploads_.insert_or_assign(id, std::move(upload));
        return true;
    }
    case RecordType::PutPart:
    {
        std::string id = in.text();
        uint32_t number = in.u32();
        Part part = decode_part(in);

        if (!in.ok() || !valid_chunks(part.chunks))
        {
            return false;
        }

        auto upload = uploads_.find(id);

        if (upload == uploads_.end())
        {
            return true;
        }

        if (auto old = upload->second.parts.find(number); old != upload->second.parts.end())
        {
            count_chunks(old->second.chunks, -1, true);
            upload->second.bytes -= old->second.size;
        }

        count_chunks(part.chunks, 1, true);
        upload->second.bytes += part.size;
        upload->second.used = std::chrono::steady_clock::now();
        upload->second.parts.insert_or_assign(number, std::move(part));
        return true;
    }
    case RecordType::AbortUpload:
    {
        std::string id = in.text();

        if (!in.ok())
        {
            return false;
        }

        if (auto upload = uploads_.find(id); upload != uploads_.end())
        {
            for (const auto &[number, part] : upload->second.parts)
            {
                count_chunks(part.chunks, -1, true);
            }

            uploads_.erase(upload);
        }

        return true;
    }
    case RecordType::CompleteUpload:
    {
        std::string id = in.text();
        std::vector<uint32_t> numbers;

        for (uint32_t count = in.u32(); count > 0 && in.ok(); count--)
        {
            numbers.push_back(in.u32());
        }

        Object object = decode_object(in);

        if (!in.ok() || !valid_chunks(object.chunks))
        {
            return false;
        }

        auto bucket = buckets_.find(object.info.bucket);

        if (bucket == buckets_.end())
        {
            return true;
        }

        auto upload = uploads_.find(id);

        // The snapshot saw the upload completed, it holds the object or what came after it
        if (upload == uploads_.end())
        {
            remember(ChangeKind::Put, sequence, object.info.bucket, object.info.key);
            return true;
        }

        // A log broken before a part was written ends its replay there, a later log can name the part anyway: the object stays out, the store opens
        // The same goes for a part that isn't the one the object was made of, the upload keeps what it has
        if (!std::ranges::all_of(numbers, [&](uint32_t number) { return upload->second.parts.contains(number); }) ||
            (replaying_ && etag_of(upload->second, numbers) != object.info.etag))
        {
            return true;
        }

        // The chunks of the parts become the chunks of the object, nothing is copied
        for (uint32_t number : numbers)
        {
            const Part &part = upload->second.parts.at(number);

            object.chunks.insert(object.chunks.end(), part.chunks.begin(), part.chunks.end());
        }

        for (const auto &[number, part] : upload->second.parts)
        {
            count_chunks(part.chunks, -1, true);
        }

        uploads_.erase(upload);
        object.info.sequence = sequence;
        remember(ChangeKind::Put, sequence, object.info.bucket, object.info.key);
        place_object(bucket->second, std::move(object));
        return true;
    }
    case RecordType::Relocate:
    {
        std::shared_ptr<Object> moved; // The object of the last entry with its new places, the entries of one object follow each other

        for (uint32_t count = in.u32(); count > 0; count--)
        {
            std::string_view bucket_name = in.view();
            std::string_view key = in.view();
            uint64_t version = in.u64();
            uint32_t index = in.u32();
            std::vector<Location> pair = decode_chunks(in);

            if (!in.ok() || pair.size() != 2 || !valid_chunks(pair))
            {
                return false;
            }

            if (!moved || moved->info.key != key || moved->info.bucket != bucket_name)
            {
                auto bucket = buckets_.find(bucket_name);

                if (bucket == buckets_.end())
                {
                    continue;
                }

                auto object = bucket->second.find(key);

                if (object == bucket->second.end())
                {
                    continue;
                }

                // Readers can hold the old one, it stays as it is
                moved = std::make_shared<Object>(*object->second);
                object->second = moved;
            }

            // A newer version wrote other chunks, the copy is garbage now
            if (moved->info.sequence != version || index >= moved->chunks.size() || moved->chunks[index] != pair[0])
            {
                continue;
            }

            count_chunks({pair[0]}, -1, false);
            count_chunks({pair[1]}, 1, false);
            moved->chunks[index] = pair[1];
        }

        return in.ok();
    }
    }

    return false;
}

/**
 * Check, write to the log, apply, and answer
 */
void Engine::commit(tsunagi::Loop &loop, RecordType type, std::string payload, Check check, std::function<void()> after_apply, DoneCallback callback,
                    uint64_t inline_bytes)
{
    std::shared_ptr<LogFile> log;
    auto record = std::make_shared<std::string>();
    uint64_t file_offset = 0;
    uint64_t start = 0;
    uint64_t end = 0;

    std::optional<Error> refused;

    // An object without bytes takes room too, in the log and in the memory
    if (grows(type) && !has_room(payload.size(), kRecordShare))
    {
        callback(fail(Error::NoSpace));
        return;
    }

    {
        std::scoped_lock lock(mutex_);

        if (broken_ || stalled_ > 0 || !log_)
        {
            refused = Error::Io;
        }
        else if (check)
        {
            refused = check();
        }

        if (!refused)
        {
            uint64_t sequence = ++sequence_;

            apply(type, sequence, payload);

            if (after_apply)
            {
                after_apply();
            }

            *record = frame(type, sequence, payload);
            log = log_;
            file_offset = log->size;
            log->size += record->size();
            log->last_sequence = sequence;
            start = log_position_;
            end = log_position_ += record->size();
            log_writes_.emplace(start, end);
            log_since_snapshot_ += weight_of(record->size(), inline_bytes);
        }
    }

    // A callback can call the engine again, so none runs under the lock
    if (refused)
    {
        callback(fail(*refused));
        return;
    }

    auto job = std::make_shared<LogWrite>();

    job->record = std::move(record);
    job->log = std::move(log);
    job->file_offset = file_offset;
    job->start = start;
    job->end = end;
    job->loop = &loop;
    job->callback = std::move(callback);

    write_log(std::move(job), loop);
}

/**
 * Write a record of the log
 */
void Engine::write_log(std::shared_ptr<LogWrite> job, tsunagi::Loop &loop)
{
    auto self = shared_from_this();

    job->file = std::make_unique<File>(loop, job->log->file.fd(), false);
    job->file->write(job->file_offset, *job->record, [self, job, &loop](IoResult written)
    {
        self->logged(job, loop, written ? std::error_code() : written.error());
    });
}

/**
 * What came of a write of the log
 */
void Engine::logged(std::shared_ptr<LogWrite> job, tsunagi::Loop &loop, std::error_code problem)
{
    std::vector<SyncWaiter> late;
    bool again = false;
    bool answer = false;
    bool start = false;

    // The next try is on another loop, and a file goes on the thread of its own
    job->file.reset();

    auto self = shared_from_this();

    {
        std::scoped_lock lock(mutex_);

        // A full disk frees up: the record goes again to its place, the ones after it stay unanswered until it is there,
        // a restart could never read past a hole in the log
        // Without room the tries never end, the store takes changes again as soon as there is some
        if (problem && keeper_ && (job->tries < log_tries || is_full(problem)))
        {
            stalled_ += job->tries == 0 ? 1 : 0;
            job->tries++;
            log_retries_.insert(job);
            again = true;

            // But nobody waits for ever: its caller and those behind it get a failure, what they changed may still be kept, like after a crash
            if (job->tries > log_tries && !job->answered)
            {
                auto split = std::ranges::partition(log_sync_.waiters, [&job](const SyncWaiter &waiter) { return waiter.need <= job->start; });

                late.assign(std::make_move_iterator(split.begin()), std::make_move_iterator(split.end()));
                log_sync_.waiters.erase(split.begin(), split.end());
                job->answered = true;
                answer = true;
            }

            // The tries go on with the loop of the keeper, the loop of the caller can be gone by then
            tsunagi::Loop *home = &keeper_->loop();

            home->post([self, job, home] { self->retry_log(job, *home); });
        }
        else
        {
            if (job->tries > 0)
            {
                stalled_--;
                log_retries_.erase(job);
            }

            log_writes_.erase(job->start);
            log_written_ = log_writes_.empty() ? log_position_ : log_writes_.begin()->first;
            dirty_logs_.insert(job->log);

            // Memory has the change but the disk doesn't, writing more would build on a lie
            if (problem)
            {
                broken_ = true;
            }

            answer = !std::exchange(job->answered, true);

            // Its caller doesn't ask for the sync anymore, the records behind it may wait for one
            if (!problem && !answer && !log_sync_.running && !log_sync_.waiters.empty())
            {
                log_sync_.running = true;
                start = true;
            }
        }
    }

    if (again)
    {
        if (answer)
        {
            run_on(job->loop, &loop, [callback = std::move(job->callback)] { callback(fail(Error::NoSpace)); });
        }

        for (SyncWaiter &waiter : late)
        {
            run_on(waiter.loop, &loop, [callback = std::move(waiter.callback)] { callback(fail(Error::NoSpace)); });
        }

        return;
    }

    if (problem)
    {
        // Records after the hole would be lost at a restart, none of them is answered as kept
        finish_sync(log_sync_, loop, 0, true);

        if (answer)
        {
            run_on(job->loop, &loop, [callback = std::move(job->callback)] { callback(fail(Error::Io)); });
        }

        return;
    }

    if (start)
    {
        run_on(&syncer_->loop(), &loop, [self] { self->run_log_sync(self->syncer_->loop()); });
    }

    if (!answer)
    {
        return;
    }

    run_on(job->loop, &loop, [self, job]
    {
        self->request_log_sync(*job->loop, job->end, [self, callback = std::move(job->callback)](std::expected<void, Error> synced)
        {
            callback(synced);

            if (synced)
            {
                self->maybe_snapshot();
            }
        });
    });
}

/**
 * Write a record of the log again a little later
 */
void Engine::retry_log(std::shared_ptr<LogWrite> job, tsunagi::Loop &loop)
{
    if (!job->timer)
    {
        job->timer = std::make_unique<tsunagi::Timer>(loop);
    }

    std::weak_ptr<Engine> engine = weak_from_this();
    std::weak_ptr<LogWrite> waiting = job;

    job->timer->after(kLogRetryEvery, [engine, waiting, &loop]
    {
        auto self = engine.lock();
        auto job = waiting.lock();

        if (self && job)
        {
            self->write_log(job, loop);
        }
    });
}

/**
 * Wait until the log is on the disk up to a place
 */
void Engine::request_log_sync(tsunagi::Loop &loop, uint64_t end, DoneCallback callback)
{
    if (!options_.sync)
    {
        callback({});
        return;
    }

    bool durable = false;
    bool start = false;
    bool broken = false;
    bool behind = false;

    {
        std::scoped_lock lock(mutex_);

        durable = log_sync_.durable >= end;
        broken = !durable && broken_;

        // A record before this place waits for room and nobody waits for it anymore
        behind = !durable && std::ranges::any_of(log_retries_, [end](const auto &job) { return job->answered && job->start < end; });

        if (!durable && !broken && !behind)
        {
            log_sync_.waiters.push_back({&loop, end, std::move(callback)});
            start = !log_sync_.running;
            log_sync_.running = true;
        }
    }

    if (durable)
    {
        callback({});
        return;
    }

    // After a failed fsync the next one says yes for pages the kernel dropped, nothing that wasn't kept before is kept now
    if (broken || behind)
    {
        callback(fail(broken ? Error::Io : Error::NoSpace));
        return;
    }

    if (start)
    {
        auto self = shared_from_this();

        syncer_->loop().post([self] { self->run_log_sync(self->syncer_->loop()); });
    }
}

/**
 * Sync the log files that got records, this is only durable up to the first record that is still in the air
 */
void Engine::run_log_sync(tsunagi::Loop &loop)
{
    uint64_t target = 0;
    std::vector<int> fds;
    std::vector<std::shared_ptr<LogFile>> files;

    {
        std::scoped_lock lock(mutex_);

        target = log_written_;

        for (const auto &file : dirty_logs_)
        {
            fds.push_back(file->file.fd());
            files.push_back(file);
        }

        dirty_logs_.clear();
    }

    auto self = shared_from_this();

    sync_all(loop, fds, [self, &loop, target, files](bool ok) { self->finish_sync(self->log_sync_, loop, target, !ok); });
}

/**
 * Wait until written chunks are on the disk
 */
void Engine::sync_data(tsunagi::Loop &loop, uint64_t generation, DoneCallback callback)
{
    if (!options_.sync || generation == 0)
    {
        callback({});
        return;
    }

    bool durable = false;
    bool start = false;
    bool broken = false;

    {
        std::scoped_lock lock(mutex_);

        durable = data_sync_.durable >= generation;
        broken = !durable && broken_;

        if (!durable && !broken)
        {
            data_sync_.waiters.push_back({&loop, generation, std::move(callback)});
            start = !data_sync_.running;
            data_sync_.running = true;
        }
    }

    if (durable)
    {
        callback({});
        return;
    }

    if (broken)
    {
        callback(fail(Error::Io));
        return;
    }

    if (start)
    {
        auto self = shared_from_this();

        syncer_->loop().post([self] { self->run_data_sync(self->syncer_->loop()); });
    }
}

void Engine::run_data_sync(tsunagi::Loop &loop)
{
    uint64_t target = 0;
    std::vector<int> fds;
    std::vector<std::shared_ptr<Segment>> held;

    {
        std::scoped_lock lock(mutex_);

        target = written_generation_;

        for (uint32_t id : dirty_segments_)
        {
            if (auto segment = segments_.find(id); segment != segments_.end())
            {
                fds.push_back(segment->second->file.fd());
                held.push_back(segment->second);
            }
        }

        dirty_segments_.clear();
    }

    auto self = shared_from_this();

    sync_all(loop, fds, [self, &loop, target, held](bool ok) { self->finish_sync(self->data_sync_, loop, target, !ok); });
}

/**
 * Answer the waiters that a round covered, and start the next round if someone still waits for more
 */
void Engine::finish_sync(SyncState &state, tsunagi::Loop &loop, uint64_t reached, bool failed)
{
    std::vector<SyncWaiter> ready;
    bool again = false;

    {
        std::scoped_lock lock(mutex_);

        // A round that started before another one failed still can't promise anything, its fsync may have said yes for dropped pages
        failed = failed || broken_;

        if (failed)
        {
            broken_ = true;
            ready = std::move(state.waiters);
            state.waiters.clear();
        }
        else
        {
            state.durable = std::max(state.durable, reached);

            auto split = std::ranges::partition(state.waiters, [&state](const auto &waiter) { return waiter.need > state.durable; });

            ready.assign(std::make_move_iterator(split.begin()), std::make_move_iterator(split.end()));
            state.waiters.erase(split.begin(), split.end());
        }

        // The waiters that are left need writes that are done by now, or a write in the air that will ask again itself
        uint64_t available = &state == &log_sync_ ? log_written_ : written_generation_;

        again = !state.waiters.empty() && available > state.durable;
        state.running = again;
    }

    // The callback moves to its loop, what it holds is let go there and not here
    for (auto &waiter : ready)
    {
        run_on(waiter.loop, &loop, [callback = std::move(waiter.callback), failed]
        {
            callback(failed ? std::expected<void, Error>(fail(Error::Io)) : std::expected<void, Error>());
        });
    }

    if (again)
    {
        if (&state == &log_sync_)
        {
            run_log_sync(loop);
        }
        else
        {
            run_data_sync(loop);
        }
    }
}

/**
 * Mark a written chunk
 */
uint64_t Engine::mark_written(uint32_t segment)
{
    std::scoped_lock lock(mutex_);

    dirty_segments_.insert(segment);

    return ++written_generation_;
}

/**
 * Get room for a chunk
 */
void Engine::allocate(tsunagi::Loop &loop, uint64_t bytes, uint64_t share, Callback<Allocation> callback)
{
    std::optional<Allocation> allocation;
    bool start = false;

    if (!has_room(bytes, share))
    {
        callback(fail(Error::NoSpace));
        return;
    }

    {
        std::scoped_lock lock(mutex_);

        // A new segment takes any chunk, one from a time with bigger segments has to go somewhere too
        if (current_ && (current_->size == 0 || current_->size + bytes <= options_.segment_size))
        {
            // Built in place, a temporary lease would let its segment go in its destructor
            allocation = Allocation{current_, current_->size, std::shared_ptr<Lease>(new Lease{shared_from_this(), current_})};
            current_->size += bytes;
            current_->leases++;
        }
        else
        {
            auto self = shared_from_this();

            room_waiters_.emplace_back(&loop, [self, &loop, bytes, share, callback](bool ok)
            {
                if (!ok)
                {
                    callback(fail(Error::Io));
                    return;
                }

                self->allocate(loop, bytes, share, callback);
            });

            start = !opening_segment_;
            opening_segment_ = true;
        }
    }

    // Outside of the lock, the writer starts its write at once
    if (allocation)
    {
        callback(std::move(*allocation));
        return;
    }

    if (start)
    {
        open_segment(loop);
    }
}

/**
 * Start a new segment, writers that wait continue on their own loops
 */
void Engine::open_segment(tsunagi::Loop &loop)
{
    uint32_t id = 0;

    {
        std::scoped_lock lock(mutex_);

        id = next_segment_++;
    }

    std::string path = options_.path + "/data/" + hex_name(id, 8, ".seg");
    auto self = shared_from_this();

    File::open(loop, path, {.read = true, .write = true, .create = true, .exclusive = true}, [self, &loop, id, path](tsunagi::fs::OpenResult opened)
    {
        auto answer = [self, &loop](bool ok)
        {
            std::vector<std::pair<tsunagi::Loop *, std::function<void(bool)>>> waiters;

            {
                std::scoped_lock lock(self->mutex_);

                waiters = std::move(self->room_waiters_);
                self->room_waiters_.clear();
                self->opening_segment_ = false;
            }

            for (auto &[target, waiter] : waiters)
            {
                run_on(target, &loop, [waiter, ok] { waiter(ok); });
            }
        };

        if (!opened)
        {
            answer(false);
            return;
        }

        auto segment = std::make_shared<Segment>(Segment{id, path, std::move(*opened)});

        // The name of the new file must survive a crash before anything points into it
        sync_folder(loop, *self->data_folder_, [self, &loop, segment, answer](bool ok)
        {
            if (ok)
            {
                std::scoped_lock lock(self->mutex_);

                self->segments_.emplace(segment->id, segment);
                self->current_ = segment;
            }
            else
            {
                tsunagi::fs::remove(loop, segment->path, [](tsunagi::fs::DoneResult) {});
            }

            answer(ok);
        });
    });
}

/**
 * Start a new log file
 */
void Engine::open_log(tsunagi::Loop &loop, std::function<void(bool)> done)
{
    uint64_t number = 0;

    {
        std::scoped_lock lock(mutex_);

        number = next_log_++;
    }

    std::string path = options_.path + "/log/" + hex_name(number, 16, ".log");
    auto self = shared_from_this();

    File::open(loop, path, {.read = true, .write = true, .create = true, .exclusive = true}, [self, &loop, number, path, done](tsunagi::fs::OpenResult opened)
    {
        if (!opened)
        {
            done(false);
            return;
        }

        auto log = std::make_shared<LogFile>(LogFile{number, path, std::move(*opened)});

        sync_folder(loop, *self->log_folder_, [self, &loop, log, done](bool ok)
        {
            if (ok)
            {
                std::scoped_lock lock(self->mutex_);

                self->logs_.push_back(log);
                self->log_ = log;
            }
            else
            {
                tsunagi::fs::remove(loop, log->path, [](tsunagi::fs::DoneResult) {});
            }

            done(ok);
        });
    });
}

/**
 * Create a bucket
 */
void Engine::create_bucket(tsunagi::Loop &loop, std::string name, DoneCallback callback)
{
    if (!valid_bucket(name))
    {
        callback(fail(Error::InvalidName));
        return;
    }

    Encoder payload;

    payload.text(name);

    commit(loop, RecordType::CreateBucket, std::move(payload.bytes()), [this, name]() -> std::optional<Error>
    {
        if (buckets_.contains(name))
        {
            return Error::BucketExists;
        }

        return buckets_.size() < options_.max_buckets ? std::nullopt : std::optional(Error::TooMany);
    }, nullptr, std::move(callback));
}

/**
 * Drop a bucket
 */
void Engine::drop_bucket(tsunagi::Loop &loop, std::string name, DoneCallback callback)
{
    std::vector<std::string> left;

    {
        std::scoped_lock lock(mutex_);

        if (auto bucket = buckets_.find(name); bucket != buckets_.end() && bucket->second.empty())
        {
            for (const auto &[id, upload] : uploads_)
            {
                if (upload.bucket == name)
                {
                    left.push_back(id);
                }
            }
        }
    }

    auto self = shared_from_this();

    // An upload doesn't outlive its bucket, a later bucket of the same name would get its object
    abort_uploads(loop, std::move(left), [self, &loop, name, callback]
    {
        Encoder payload;

        payload.text(name);

        self->commit(loop, RecordType::DropBucket, std::move(payload.bytes()), [self, name]() -> std::optional<Error>
        {
            auto bucket = self->buckets_.find(name);

            if (bucket == self->buckets_.end())
            {
                return Error::BucketNotFound;
            }

            // An upload can have begun since the ones before were forgotten
            bool used = !bucket->second.empty() || std::ranges::any_of(self->uploads_, [&name](const auto &upload) { return upload.second.bucket == name; });

            return used ? std::optional(Error::BucketNotEmpty) : std::nullopt;
        }, nullptr, callback);
    });
}

/**
 * Get the names of the buckets
 */
std::vector<std::string> Engine::buckets() const
{
    std::scoped_lock lock(mutex_);
    std::vector<std::string> names;

    for (const auto &[name, objects] : buckets_)
    {
        names.push_back(name);
    }

    return names;
}

/**
 * Start writing an object
 */
std::expected<kura::ObjectWriter, Error> Engine::put(tsunagi::Loop &loop, std::string bucket, std::string key, PutOptions options)
{
    if (!valid_key(key) || !valid_options(options))
    {
        return fail(Error::InvalidName);
    }

    {
        std::scoped_lock lock(mutex_);

        if (!buckets_.contains(bucket))
        {
            return fail(Error::BucketNotFound);
        }
    }

    auto core = std::make_shared<WriterCore>();

    core->engine = shared_from_this();
    core->loop = &loop;
    core->bucket = std::move(bucket);
    core->key = std::move(key);
    core->options = std::move(options);

    return ObjectWriter(std::move(core));
}

/**
 * Start writing a part
 */
std::expected<kura::ObjectWriter, Error> Engine::put_part(tsunagi::Loop &loop, std::string upload, uint32_t number)
{
    if (number == 0 || number > kMaxPartNumber)
    {
        return fail(Error::InvalidPart);
    }

    auto core = std::make_shared<WriterCore>();

    {
        std::scoped_lock lock(mutex_);

        auto found = uploads_.find(upload);

        if (found == uploads_.end())
        {
            return fail(Error::UploadNotFound);
        }

        core->bucket = found->second.bucket;
        core->key = found->second.key;
        found->second.used = std::chrono::steady_clock::now();
    }

    core->engine = shared_from_this();
    core->loop = &loop;
    core->upload = std::move(upload);
    core->number = number;

    return ObjectWriter(std::move(core));
}

/**
 * Make an object visible
 */
void Engine::commit_put(tsunagi::Loop &loop, Object object, Callback<ObjectInfo> callback, std::shared_ptr<std::string> inline_chunk)
{
    Encoder payload;
    auto result = std::make_shared<ObjectInfo>();
    std::string bucket = object.info.bucket;
    std::string key = object.info.key;
    uint64_t inline_bytes = inline_chunk ? inline_chunk->size() : 0;

    encode_object(payload, object);

    if (inline_chunk)
    {
        payload.text(*inline_chunk);
    }

    commit(loop, inline_chunk ? RecordType::PutInline : RecordType::Put, std::move(payload.bytes()), [this, bucket]() -> std::optional<Error>
    {
        return buckets_.contains(bucket) ? std::nullopt : std::optional(Error::BucketNotFound);
    }, [this, result, bucket, key] { *result = buckets_.at(bucket).at(key)->info; }, [result, callback](std::expected<void, Error> done)
    {
        if (!done)
        {
            callback(fail(done.error()));
            return;
        }

        callback(*result);
    }, inline_bytes);
}

/**
 * Make a part visible
 */
void Engine::commit_part(tsunagi::Loop &loop, std::string upload, uint32_t number, Part part, Callback<ObjectInfo> callback)
{
    Encoder payload;
    ObjectInfo info;

    info.size = part.size;
    info.etag = to_hex(part.hash.data(), part.hash.size());

    payload.text(upload);
    payload.u32(number);
    encode_part(payload, part);

    commit(loop, RecordType::PutPart, std::move(payload.bytes()), [this, upload, number, size = part.size]() -> std::optional<Error>
    {
        auto found = uploads_.find(upload);

        if (found == uploads_.end())
        {
            return Error::UploadNotFound;
        }

        auto old = found->second.parts.find(number);
        uint64_t others = found->second.bytes - (old == found->second.parts.end() ? 0 : old->second.size);

        return others + size <= options_.max_object_size ? std::nullopt : std::optional(Error::TooLarge);
    }, nullptr, [info, callback](std::expected<void, Error> done)
    {
        if (!done)
        {
            callback(fail(done.error()));
            return;
        }

        callback(info);
    });
}

/**
 * Get an object
 */
std::expected<std::shared_ptr<const Object>, Error> Engine::find_object(std::string_view bucket_name, std::string_view key) const
{
    std::scoped_lock lock(mutex_);

    auto bucket = buckets_.find(bucket_name);

    if (bucket == buckets_.end())
    {
        return fail(Error::BucketNotFound);
    }

    auto object = bucket->second.find(key);

    if (object == bucket->second.end())
    {
        return fail(Error::NotFound);
    }

    return object->second;
}

/**
 * Give a reader the segments of its range
 */
bool Engine::hold_segments(ReaderCore &reader) const
{
    std::scoped_lock lock(mutex_);

    const std::vector<Location> &chunks = reader.object->chunks;
    uint64_t start = reader.start;

    for (std::size_t index = reader.index; index < chunks.size() && start < reader.end && reader.position < reader.end; index++)
    {
        const Location &chunk = chunks[index];
        auto held = reader.segments.find(chunk.segment);

        if (held == reader.segments.end())
        {
            auto segment = segments_.find(chunk.segment);

            if (segment == segments_.end())
            {
                return false;
            }

            held = reader.segments.emplace(chunk.segment, segment->second).first;
        }

        // The memory for a chunk comes before its bytes, a length the segment can't have is never asked for
        if (chunk.length > held->second->size || chunk.offset > held->second->size - chunk.length)
        {
            return false;
        }

        start += chunk.length;
    }

    return true;
}

/**
 * Start reading an object
 */
std::expected<kura::ObjectReader, Error> Engine::get(tsunagi::Loop &loop, std::string_view bucket, std::string_view key, std::optional<Range> range)
{
    std::shared_ptr<const Object> last;

    while (true)
    {
        auto object = find_object(bucket, key);

        if (!object)
        {
            return fail(object.error());
        }

        // Compaction can move an object between the two locks, but one that is still the same has lost its bytes
        if (*object == last)
        {
            return fail(Error::Corrupt);
        }

        last = *object;

        auto core = std::make_shared<ReaderCore>();
        uint64_t size = last->info.size;
        uint64_t total = 0;

        core->loop = &loop;
        core->object = last;
        core->end = size;

        if (range)
        {
            if (range->offset > size || range->length > size - range->offset)
            {
                return fail(Error::InvalidRange);
            }

            core->position = range->offset;
            core->end = range->offset + range->length;
        }

        for (std::size_t index = 0; index < last->chunks.size(); index++)
        {
            if (total <= core->position)
            {
                core->index = index;
                core->start = total;
            }

            total += last->chunks[index].length;
        }

        if (total != size)
        {
            return fail(Error::Corrupt);
        }

        if (hold_segments(*core))
        {
            return ObjectReader(std::move(core));
        }
    }
}

/**
 * Get what is known about an object
 */
std::expected<ObjectInfo, Error> Engine::head(std::string_view bucket, std::string_view key) const
{
    auto object = find_object(bucket, key);

    if (!object)
    {
        return fail(object.error());
    }

    return (*object)->info;
}

/**
 * Get the next objects of one bucket
 */
std::vector<std::shared_ptr<const Object>> Engine::next_objects(Cursor &cursor) const
{
    std::vector<std::shared_ptr<const Object>> found;
    std::size_t chunks = 0;

    if (kura::detail::before_step)
    {
        kura::detail::before_step();
    }

    found.reserve(kStepObjects);

    std::scoped_lock lock(mutex_);

    for (auto bucket = buckets_.lower_bound(cursor.bucket); bucket != buckets_.end() && found.empty(); ++bucket)
    {
        auto object = bucket->first == cursor.bucket ? bucket->second.upper_bound(cursor.key) : bucket->second.begin();

        for (; object != bucket->second.end() && found.size() < kStepObjects && chunks < kStepChunks; ++object)
        {
            chunks += object->second->chunks.size();
            found.push_back(object->second);
        }
    }

    if (!found.empty())
    {
        cursor = {found.back()->info.bucket, found.back()->info.key};
    }

    return found;
}

/**
 * Delete an object
 */
void Engine::remove(tsunagi::Loop &loop, std::string bucket, std::string key, DoneCallback callback)
{
    Encoder payload;

    payload.text(bucket);
    payload.text(key);

    commit(loop, RecordType::Delete, std::move(payload.bytes()), [this, bucket, key]() -> std::optional<Error>
    {
        auto found = buckets_.find(bucket);

        if (found == buckets_.end())
        {
            return Error::BucketNotFound;
        }

        return found->second.contains(key) ? std::nullopt : std::optional(Error::NotFound);
    }, nullptr, std::move(callback));
}

/**
 * Get the objects that start with a prefix
 */
std::expected<ListPage, Error> Engine::list(std::string_view bucket_name, std::string_view prefix, std::string_view after, std::size_t limit) const
{
    std::vector<std::shared_ptr<const Object>> found;
    bool more = false;

    limit = std::min(limit, kMaxPage);

    {
        std::scoped_lock lock(mutex_);

        auto bucket = buckets_.find(bucket_name);

        if (bucket == buckets_.end())
        {
            return fail(Error::BucketNotFound);
        }

        auto object = after.empty() || after < prefix ? bucket->second.lower_bound(prefix) : bucket->second.upper_bound(after);

        for (; object != bucket->second.end() && object->first.starts_with(prefix) && !more; ++object)
        {
            if (found.size() == limit)
            {
                more = true;
            }
            else
            {
                found.push_back(object->second);
            }
        }
    }

    ListPage page;

    for (const auto &object : found)
    {
        page.objects.push_back(object->info);
    }

    // A page of nothing has no last key, nobody could go on from it
    if (more && !found.empty())
    {
        page.next = found.back()->info.key;
    }

    return page;
}

/**
 * Start an upload in parts
 */
void Engine::begin_upload(tsunagi::Loop &loop, std::string bucket, std::string key, PutOptions options, Callback<std::string> callback)
{
    if (!valid_key(key) || !valid_options(options))
    {
        callback(fail(Error::InvalidName));
        return;
    }

    bool full = false;

    {
        std::scoped_lock lock(mutex_);

        full = uploads_.size() >= options_.max_uploads;
    }

    auto self = shared_from_this();

    abort_uploads(loop, full ? old_uploads() : std::vector<std::string>(), [self, &loop, bucket, key, options, callback]
    {
        std::string id = random_id();
        Encoder payload;

        payload.text(id);
        payload.text(bucket);
        payload.text(key);
        encode_options(payload, options);

        self->commit(loop, RecordType::BeginUpload, std::move(payload.bytes()), [self, bucket]() -> std::optional<Error>
        {
            if (!self->buckets_.contains(bucket))
            {
                return Error::BucketNotFound;
            }

            return self->uploads_.size() < self->options_.max_uploads ? std::nullopt : std::optional(Error::TooMany);
        }, nullptr, [id, callback](std::expected<void, Error> done)
        {
            if (!done)
            {
                callback(fail(done.error()));
                return;
            }

            callback(id);
        });
    });
}

/**
 * Get the uploads that got no part for too long
 */
std::vector<std::string> Engine::old_uploads() const
{
    std::scoped_lock lock(mutex_);
    std::vector<std::string> old;
    auto oldest = std::chrono::steady_clock::now() - options_.upload_lifetime;

    for (const auto &[id, upload] : uploads_)
    {
        if (upload.used < oldest)
        {
            old.push_back(id);
        }
    }

    return old;
}

/**
 * Forget uploads
 */
void Engine::abort_uploads(tsunagi::Loop &loop, std::vector<std::string> ids, std::function<void()> then)
{
    if (ids.empty())
    {
        then();
        return;
    }

    auto left = std::make_shared<std::size_t>(ids.size());

    // All at once, they share one fsync
    for (std::string &id : ids)
    {
        abort_upload(loop, std::move(id), [left, then](std::expected<void, Error>)
        {
            if (--*left == 0)
            {
                then();
            }
        });
    }
}

/**
 * Get what is known about an open upload
 */
std::expected<UploadInfo, Error> Engine::find_upload(std::string_view id) const
{
    std::scoped_lock lock(mutex_);

    auto upload = uploads_.find(id);

    if (upload == uploads_.end())
    {
        return fail(Error::UploadNotFound);
    }

    return info_of(upload->first, upload->second);
}

/**
 * Get the open uploads of a bucket
 */
std::vector<UploadInfo> Engine::uploads(std::string_view bucket) const
{
    std::scoped_lock lock(mutex_);
    std::vector<UploadInfo> found;

    for (const auto &[id, upload] : uploads_)
    {
        if (upload.bucket == bucket)
        {
            found.push_back(info_of(id, upload));
        }
    }

    return found;
}

/**
 * Join the parts into one object
 */
void Engine::complete_upload(tsunagi::Loop &loop, std::string upload_id, std::vector<uint32_t> numbers, Callback<ObjectInfo> callback)
{
    Object object;
    std::vector<std::pair<uint64_t, std::array<uint8_t, 32>>> joined; // Size and hash of every part the object is made of
    std::optional<Error> refused;

    {
        std::scoped_lock lock(mutex_);

        auto upload = uploads_.find(upload_id);
        std::set<uint32_t> seen;

        if (upload == uploads_.end())
        {
            refused = Error::UploadNotFound;
        }
        else if (numbers.empty())
        {
            refused = Error::InvalidPart;
        }

        for (uint32_t number : numbers)
        {
            if (refused)
            {
                break;
            }

            auto part = upload->second.parts.find(number);

            if (part == upload->second.parts.end() || !seen.insert(number).second)
            {
                refused = Error::InvalidPart;
                break;
            }

            object.info.size += part->second.size;
            joined.emplace_back(part->second.size, part->second.hash);
        }

        // The parts of an older store had no limit together
        if (!refused && object.info.size > options_.max_object_size)
        {
            refused = Error::TooLarge;
        }

        if (!refused)
        {
            object.info.bucket = upload->second.bucket;
            object.info.key = upload->second.key;
            object.info.etag = etag_of(upload->second, numbers);
            object.info.content_type = upload->second.options.content_type;
            object.info.metadata = upload->second.options.metadata;
            object.info.created_ms = now_ms();
        }
    }

    if (refused)
    {
        callback(fail(*refused));
        return;
    }

    Encoder payload;
    auto result = std::make_shared<ObjectInfo>();
    std::string bucket = object.info.bucket;
    std::string key = object.info.key;

    payload.text(upload_id);
    payload.u32(static_cast<uint32_t>(numbers.size()));

    for (uint32_t number : numbers)
    {
        payload.u32(number);
    }

    encode_object(payload, object);

    // The parts can change between the check above and the commit, so the commit checks again under its lock:
    // the size and the etag of the object belong to the parts that were there, one that was replaced since then doesn't fit them
    commit(loop, RecordType::CompleteUpload, std::move(payload.bytes()), [this, upload_id, numbers, joined, bucket]() -> std::optional<Error>
    {
        auto upload = uploads_.find(upload_id);

        if (upload == uploads_.end())
        {
            return Error::UploadNotFound;
        }

        if (!buckets_.contains(bucket))
        {
            return Error::BucketNotFound;
        }

        for (std::size_t index = 0; index < numbers.size(); index++)
        {
            auto part = upload->second.parts.find(numbers[index]);

            if (part == upload->second.parts.end() || part->second.size != joined[index].first || part->second.hash != joined[index].second)
            {
                return Error::InvalidPart;
            }
        }

        return std::nullopt;
    }, [this, result, bucket, key] { *result = buckets_.at(bucket).at(key)->info; }, [result, callback](std::expected<void, Error> done)
    {
        if (!done)
        {
            callback(fail(done.error()));
            return;
        }

        callback(*result);
    });
}

/**
 * Forget an upload
 */
void Engine::abort_upload(tsunagi::Loop &loop, std::string upload, DoneCallback callback)
{
    Encoder payload;

    payload.text(upload);

    commit(loop, RecordType::AbortUpload, std::move(payload.bytes()), [this, upload]() -> std::optional<Error>
    {
        return uploads_.contains(upload) ? std::nullopt : std::optional(Error::UploadNotFound);
    }, nullptr, std::move(callback));
}

/**
 * Get the changes after a sequence
 */
std::expected<std::vector<Change>, Error> Engine::changes(uint64_t after, std::size_t limit) const
{
    std::scoped_lock lock(mutex_);

    if (after < changes_floor_)
    {
        return fail(Error::TooOld);
    }

    auto first = std::ranges::upper_bound(changes_, after, {}, &Change::sequence);
    auto count = std::min({limit, kMaxPage, static_cast<std::size_t>(changes_.end() - first)});

    return std::vector<Change>(first, first + static_cast<std::ptrdiff_t>(count));
}

/**
 * Get numbers for a panel
 */
Stats Engine::stats() const
{
    std::scoped_lock lock(mutex_);
    Stats stats;

    stats.buckets = buckets_.size();
    stats.uploads = static_cast<uint32_t>(uploads_.size());
    stats.sequence = sequence_;
    stats.segments = static_cast<uint32_t>(segments_.size());
    stats.objects = object_count_;
    stats.bytes = object_bytes_;
    stats.unread_records = unread_records_;

    for (const auto &[id, segment] : segments_)
    {
        stats.disk_bytes += segment->size;
    }

    return stats;
}

/**
 * Read a snapshot, false means that it is broken
 */
bool Engine::decode_snapshot(std::string_view bytes)
{
    if (bytes.size() < 4)
    {
        return false;
    }

    Decoder tail(bytes.substr(bytes.size() - 4));

    if (tail.u32() != crc32c(bytes.substr(0, bytes.size() - 4)))
    {
        return false;
    }

    Decoder in(bytes.substr(0, bytes.size() - 4));

    if (in.u32() != kSnapshotMagic || in.u32() != kSnapshotVersion)
    {
        return false;
    }

    sequence_ = in.u64();
    snapshot_sequence_ = sequence_;
    changes_floor_ = std::max(in.u64(), sequence_);
    next_segment_ = std::max(next_segment_, in.u32());

    // A bucket comes as many times as the walk took steps in it
    for (uint32_t count = in.u32(); count > 0 && in.ok(); count--)
    {
        ObjectMap &objects = buckets_[in.text()];

        for (uint64_t left = in.u64(); left > 0; left--)
        {
            Object object = decode_object(in);

            object.info.sequence = in.u64();

            if (!in.ok() || !valid_chunks(object.chunks))
            {
                return false;
            }

            place_object(objects, std::move(object));
        }
    }

    for (uint32_t count = in.u32(); count > 0 && in.ok(); count--)
    {
        std::string id = in.text();
        Upload upload;

        upload.bucket = in.text();
        upload.key = in.text();
        upload.options = decode_options(in);
        upload.used = std::chrono::steady_clock::now();

        for (uint32_t parts = in.u32(); parts > 0; parts--)
        {
            uint32_t number = in.u32();
            Part part = decode_part(in);

            if (!in.ok() || !valid_chunks(part.chunks))
            {
                return false;
            }

            count_chunks(part.chunks, 1, true);
            upload.bytes += part.size;
            upload.parts.insert_or_assign(number, std::move(part));
        }

        uploads_.insert_or_assign(id, std::move(upload));
    }

    return in.ok() && in.done();
}

/**
 * Apply the records of a log, a torn record at the end stops the replay
 * One that is whole but says nothing a store could have written gives false, going on without it could hide what was kept
 */
bool Engine::replay(std::string_view bytes, LogFile &log)
{
    std::size_t position = 0;
    bool ok = true;

    replaying_ = true;

    while (ok && bytes.size() - position >= kRecordHeader + kRecordPrefix)
    {
        Decoder header(bytes.substr(position, kRecordHeader));
        uint32_t length = header.u32();
        uint32_t crc = header.u32();

        if (length < kRecordPrefix || bytes.size() - position - kRecordHeader < length)
        {
            break;
        }

        std::string_view body = bytes.substr(position + kRecordHeader, length);

        if (crc32c(body) != crc)
        {
            break;
        }

        Decoder prefix(body.substr(0, kRecordPrefix));
        auto type = static_cast<RecordType>(prefix.u8());
        uint64_t sequence = prefix.u64();

        // A snapshot already holds what came before it
        if (sequence > sequence_)
        {
            count_hole(sequence);

            std::size_t repairs = repairs_.size();

            ok = apply(type, sequence, body.substr(kRecordPrefix));
            sequence_ = sequence;

            // They count toward the next snapshot like new ones, a store that starts often would keep every log otherwise
            log_since_snapshot_ += weight_of(kRecordHeader + length, repairs_.size() > repairs ? repairs_.back().bytes.size() : 0);
        }

        log.last_sequence = std::max(log.last_sequence, sequence);
        position += kRecordHeader + length;
    }

    replaying_ = false;

    // The end of a log is often half a record. Records that are whole behind it are another matter, they are counted and not read:
    // one of them may build on the one that is broken
    if (ok)
    {
        uint64_t unread = records_behind(bytes.substr(position), std::max(log.last_sequence, sequence_));

        // The next change takes a snapshot, the log isn't read again after it
        if (unread > 0)
        {
            log.torn = true;
            unread_records_ += unread;
            unread_before_ = unread;
            log_since_snapshot_ = std::max(log_since_snapshot_, options_.snapshot_after);
        }
    }

    return ok;
}

/**
 * Every record has the number after the one before it, also from one log to the next. The disk lost the ones that are missing: the last records
 * of a log can break without anything whole behind them, and then only the number of the next log tells
 */
void Engine::count_hole(uint64_t sequence)
{
    uint64_t missing = sequence - sequence_ - 1;
    uint64_t told = std::exchange(unread_before_, 0); // Whole ones behind the broken place were counted there

    if (missing <= told)
    {
        return;
    }

    unread_records_ += missing - told;
    log_since_snapshot_ = std::max(log_since_snapshot_, options_.snapshot_after);

    // A start that wrote nothing leaves an empty log between the two
    auto before = std::ranges::find_if(logs_.rbegin(), logs_.rend(), [](const auto &log) { return log->last_sequence > 0; });

    if (before != logs_.rend())
    {
        (*before)->torn = true;
    }
}

/**
 * Take a snapshot when the log grew enough
 */
void Engine::maybe_snapshot()
{
    {
        std::scoped_lock lock(mutex_);

        if (snapshotting_ || broken_ || !keeper_ || log_since_snapshot_ < options_.snapshot_after || std::chrono::steady_clock::now() < next_snapshot_)
        {
            return;
        }

        snapshotting_ = true;
    }

    start_snapshot([](std::expected<void, Error>) {});
}

/**
 * Replace the log with a snapshot
 */
void Engine::snapshot(tsunagi::Loop &loop, DoneCallback callback)
{
    std::optional<Error> refused;

    {
        std::scoped_lock lock(mutex_);

        // The memory holds changes the disk may have lost, a snapshot would keep them and drop the logs: the next start reads only what the disk has
        if (broken_)
        {
            refused = Error::Io;
        }
        else if (snapshotting_)
        {
            refused = Error::Busy;
        }
        else
        {
            snapshotting_ = true;
        }
    }

    if (refused)
    {
        callback(fail(*refused));
        return;
    }

    start_snapshot([&loop, callback = std::move(callback)](std::expected<void, Error> result) mutable
    {
        loop.post([callback = std::move(callback), result] { callback(result); });
    });
}

namespace kura::detail
{
    // Writes the memory of the store as one file on the loop of the keeper, the store goes on meanwhile
    //
    // The walk takes the lock only for a few objects at a time, so the file holds some changes that came after its start and misses others.
    // The log of everything since the start stays: a replay over the file ends in the right memory, whatever part of the changes it has seen.
    // Two rules make that true: the uploads are walked before the objects, an upload that is completed meanwhile is then in the file as one
    // of the two at least; and the file takes its place only when every record whose change it may have seen is on the disk
    struct SnapshotTask : std::enable_shared_from_this<SnapshotTask>
    {
        std::shared_ptr<Engine> engine;
        tsunagi::Loop *loop;
        DoneCallback callback;
        std::string path; // It has this name until it is whole
        std::shared_ptr<File> file;

        Encoder piece;
        Encoder uploads;
        uint32_t upload_count = 0;
        uint32_t sections = 0; // Every step of the walk is a bucket with a few of its objects
        Cursor cursor;
        uint64_t offset = kSnapshotHeader;
        uint32_t crc = 0; // Of everything behind the header

        uint64_t covered = 0; // The last change before the walk, the replay starts behind it
        uint64_t floor = 0;
        uint64_t weight = 0;
        uint64_t generation = 0;
        uint64_t log_end = 0;

        // New records go to a new log first, so every old log is covered by the snapshot
        void start()
        {
            bool used = false;

            {
                std::scoped_lock lock(engine->mutex_);

                used = engine->log_->size > 0;
            }

            if (!engine->has_room(kSnapshotPiece, kKeeperShare))
            {
                finish(fail(Error::NoSpace));
                return;
            }

            if (!used)
            {
                begin();
                return;
            }

            engine->open_log(*loop, [self = shared_from_this()](bool ok)
            {
                if (!ok)
                {
                    self->finish(fail(Error::Io));
                    return;
                }

                self->begin();
            });
        }

        void begin()
        {
            {
                std::scoped_lock lock(engine->mutex_);

                covered = engine->sequence_;
                floor = engine->changes_floor_;
                weight = std::exchange(engine->log_since_snapshot_, 0);

                // A bucket without objects gives the walk nothing
                for (const auto &[name, objects] : engine->buckets_)
                {
                    piece.text(name);
                    piece.u64(0);
                    sections++;
                }
            }

            for (std::string last; next_upload(last);)
            {
            }

            // What a crash left there goes, and nobody else's file is written
            tsunagi::fs::remove(*loop, path, [self = shared_from_this()](tsunagi::fs::DoneResult)
            {
                File::open(*self->loop, self->path, {.read = true, .write = true, .create = true, .exclusive = true, .no_follow = true}, [self](tsunagi::fs::OpenResult opened)
                {
                    if (!opened)
                    {
                        self->finish(fail(is_full(opened.error()) ? Error::NoSpace : Error::Io));
                        return;
                    }

                    self->file = std::make_shared<File>(std::move(*opened));
                    self->fill();
                });
            });
        }

        bool next_upload(std::string &last)
        {
            std::scoped_lock lock(engine->mutex_);

            auto next = engine->uploads_.upper_bound(last);

            if (next == engine->uploads_.end())
            {
                return false;
            }

            const auto &[id, upload] = *next;

            uploads.text(id);
            uploads.text(upload.bucket);
            uploads.text(upload.key);
            encode_options(uploads, upload.options);
            uploads.u32(static_cast<uint32_t>(upload.parts.size()));

            for (const auto &[number, part] : upload.parts)
            {
                uploads.u32(number);
                encode_part(uploads, part);
            }

            upload_count++;
            last = id;

            return true;
        }

        // Only the walk itself needs the lock, the objects never change
        void fill()
        {
            while (piece.bytes().size() < kSnapshotPiece)
            {
                auto objects = engine->next_objects(cursor);

                if (objects.empty())
                {
                    end();
                    return;
                }

                piece.text(cursor.bucket);
                piece.u64(objects.size());
                sections++;

                for (const auto &object : objects)
                {
                    encode_object(piece, *object);
                    piece.u64(object->info.sequence);
                }
            }

            append([self = shared_from_this()] { self->fill(); });
        }

        void end()
        {
            Encoder header;
            uint32_t next_segment = 0;

            {
                std::scoped_lock lock(engine->mutex_);

                generation = engine->written_generation_;
                log_end = engine->log_position_;
                next_segment = engine->next_segment_;
            }

            piece.u32(upload_count);
            piece.bytes().append(uploads.bytes());
            header.u32(kSnapshotMagic);
            header.u32(kSnapshotVersion);
            header.u64(covered);
            header.u64(floor);
            header.u32(next_segment);
            header.u32(sections);

            append([self = shared_from_this(), header = header.bytes()]
            {
                Encoder tail;

                tail.u32(crc32c_join(crc32c(header), self->crc, self->offset - kSnapshotHeader));

                self->write(self->offset, tail.bytes(), [self, header]
                {
                    self->write(0, header, [self] { self->wait(); });
                });
            });
        }

        // Send the piece behind the others
        void append(std::function<void()> next)
        {
            std::string bytes = std::exchange(piece.bytes(), {});
            uint64_t place = offset;

            crc = crc32c(bytes, crc);
            offset += bytes.size();
            write(place, std::move(bytes), std::move(next));
        }

        void write(uint64_t place, std::string bytes, std::function<void()> next)
        {
            if (stopped())
            {
                return;
            }

            // The last bytes of a disk belong to the log
            if (!engine->has_room(bytes.size(), kKeeperShare))
            {
                finish(fail(Error::NoSpace));
                return;
            }

            auto held = std::make_shared<std::string>(std::move(bytes));

            file->write(place, *held, [self = shared_from_this(), held, next](IoResult written)
            {
                if (!written)
                {
                    self->finish(fail(is_full(written.error()) ? Error::NoSpace : Error::Io));
                    return;
                }

                next();
            });
        }

        // A small object may only be safe in the log so far, its segment reaches the disk before the old logs can go
        void wait()
        {
            engine->sync_data(engine->syncer_->loop(), generation, then([self = shared_from_this()]
            {
                self->engine->request_log_sync(self->engine->syncer_->loop(), self->log_end, self->then([self] { self->replace(); }));
            }));
        }

        // The answers of the syncs come on another thread, the next step is one of the keeper
        DoneCallback then(std::function<void()> next)
        {
            return [self = shared_from_this(), next](std::expected<void, Error> synced)
            {
                self->engine->on_keeper([self, next, synced]
                {
                    if (!synced)
                    {
                        self->finish(synced);
                        return;
                    }

                    next();
                });
            };
        }

        // The rename swaps the old snapshot for the new one in one step
        void replace()
        {
            if (stopped())
            {
                return;
            }

            file->sync([self = shared_from_this()](tsunagi::fs::DoneResult synced)
            {
                if (!synced)
                {
                    self->finish(fail(Error::Io));
                    return;
                }

                tsunagi::fs::rename(*self->loop, self->path, self->engine->options_.path + "/snapshot", [self](tsunagi::fs::DoneResult renamed)
                {
                    if (!renamed)
                    {
                        self->finish(fail(Error::Io));
                        return;
                    }

                    sync_folder(*self->loop, *self->engine->root_folder_, [self](bool ok)
                    {
                        if (!ok)
                        {
                            self->finish(fail(Error::Io));
                            return;
                        }

                        self->drop_logs();
                    });
                });
            });
        }

        void drop_logs()
        {
            std::vector<std::shared_ptr<LogFile>> old;

            {
                std::scoped_lock lock(engine->mutex_);

                engine->snapshot_sequence_ = covered;

                auto split = std::ranges::partition(engine->logs_, [&](const auto &log) { return log == engine->log_ || log->last_sequence > covered; });

                old.assign(split.begin(), split.end());
                engine->logs_.erase(split.begin(), split.end());
            }

            for (const auto &log : old)
            {
                // Whoever looks for what is missing finds the records there
                if (log->torn)
                {
                    tsunagi::fs::rename(*loop, log->path, log->path + ".broken", [](tsunagi::fs::DoneResult) {});
                    continue;
                }

                tsunagi::fs::remove(*loop, log->path, [](tsunagi::fs::DoneResult) {});
            }

            finish({});
        }

        // The store goes away: nothing new starts and nobody is told
        bool stopped()
        {
            {
                std::scoped_lock lock(engine->mutex_);

                if (engine->keeper_)
                {
                    return false;
                }
            }

            tsunagi::fs::remove(*loop, path, [](tsunagi::fs::DoneResult) {});

            return true;
        }

        void finish(std::expected<void, Error> result)
        {
            // Half a snapshot is only in the way, more than ever when the disk was full
            if (!result)
            {
                tsunagi::fs::remove(*loop, path, [](tsunagi::fs::DoneResult) {});
            }

            {
                std::scoped_lock lock(engine->mutex_);

                engine->snapshotting_ = false;

                if (!result)
                {
                    engine->log_since_snapshot_ += weight;
                    engine->next_snapshot_ = std::chrono::steady_clock::now() + kSnapshotRetryAfter;
                }
            }

            callback(result);
        }
    };
} // namespace kura::detail

/**
 * Start a snapshot, the caller set snapshotting_
 */
void Engine::start_snapshot(DoneCallback callback)
{
    auto task = std::make_shared<SnapshotTask>();

    task->engine = shared_from_this();
    task->callback = std::move(callback);
    task->path = options_.path + "/snapshot.tmp";

    std::scoped_lock lock(mutex_);

    if (keeper_)
    {
        task->loop = &keeper_->loop();
        task->loop->post([task] { task->start(); });
    }
}

namespace kura::detail
{
    // Copies the live chunks out of mostly empty segments, points the objects to the copies and removes what is left
    // It empties one segment after the other: each gives its room back before the next one needs some, and one that fails leaves only itself behind
    struct CompactTask : std::enable_shared_from_this<CompactTask>
    {
        struct Move
        {
            std::shared_ptr<const Object> object;
            uint32_t index;
            Location to = {};
        };

        struct Candidate
        {
            std::shared_ptr<Segment> segment;
            std::vector<Move> moves = {};
            uint64_t bytes = 0; // What the copies take
        };

        tsunagi::Loop *loop;
        std::shared_ptr<Engine> engine;
        Callback<CompactResult> callback;
        std::vector<Candidate> candidates; // The emptiest first
        std::map<uint32_t, std::size_t> places; // From the number of a segment to its candidate
        Cursor cursor;
        std::size_t current = 0; // The candidate that is being emptied
        std::size_t first = 0;   // The batch of its moves
        std::size_t last = 0;
        std::vector<std::shared_ptr<Lease>> leases;
        uint64_t generation = 0;
        CompactResult result;
        bool short_of_room = false;

        void finish(std::expected<CompactResult, Error> answer)
        {
            leases.clear();

            {
                std::scoped_lock lock(engine->mutex_);

                engine->compacting_ = false;
            }

            auto finished = std::move(callback);
            finished(answer);
        }

        void start(double live_below)
        {
            std::optional<Error> refused;

            {
                std::scoped_lock lock(engine->mutex_);

                if (engine->compacting_ || engine->broken_)
                {
                    refused = engine->compacting_ ? Error::Busy : Error::Io;
                }
                else if (engine->unread_records_ > 0)
                {
                    refused = Error::Corrupt;
                }
                else
                {
                    choose(live_below);
                    engine->compacting_ = true;
                }
            }

            if (refused)
            {
                callback(fail(*refused));
                return;
            }

            walk();
        }

        // Pick the segments, the caller holds the lock
        void choose(double live_below)
        {
            std::vector<std::pair<uint64_t, std::shared_ptr<Segment>>> chosen;

            // A segment that a writer or an upload still uses can't move, its bytes aren't counted as live yet
            for (const auto &[id, segment] : engine->segments_)
            {
                if (segment != engine->current_ && segment->leases == 0 && segment->upload_refs == 0 &&
                    (segment->live == 0 || static_cast<double>(segment->live) < static_cast<double>(segment->size) * live_below))
                {
                    chosen.emplace_back(segment->live, segment);
                }
            }

            std::ranges::sort(chosen, {}, [](const auto &entry) { return std::pair(entry.first, entry.second->id); });

            for (auto &[live, segment] : chosen)
            {
                if (live > 0)
                {
                    places.emplace(segment->id, candidates.size());
                }

                candidates.push_back({segment});
            }
        }

        // Find the chunks in them a few objects at a time, everything else on this loop goes on between two steps
        void walk()
        {
            auto objects = places.empty() ? std::vector<std::shared_ptr<const Object>>() : engine->next_objects(cursor);

            if (objects.empty())
            {
                next_candidate();
                return;
            }

            for (const auto &object : objects)
            {
                for (uint32_t index = 0; index < object->chunks.size(); index++)
                {
                    if (auto place = places.find(object->chunks[index].segment); place != places.end())
                    {
                        Candidate &candidate = candidates[place->second];

                        candidate.moves.push_back({object, index});
                        candidate.bytes += chunk_space(object->chunks[index].length);
                    }
                }
            }

            loop->next_tick([self = shared_from_this()] { self->walk(); });
        }

        void next_candidate()
        {
            // Without copies it only gives room, that is always welcome
            while (current < candidates.size() && candidates[current].bytes > 0 && !engine->has_room(candidates[current].bytes, kKeeperShare))
            {
                short_of_room = true;
                current++;
            }

            if (current == candidates.size())
            {
                sync_names();
                return;
            }

            first = 0;
            last = 0;
            next_batch();
        }

        void next_batch()
        {
            const std::vector<Move> &moves = candidates[current].moves;
            uint64_t bytes = 0;

            first = last;

            while (last < moves.size() && last - first < kBatchMoves && bytes < kBatchBytes)
            {
                bytes += chunk_space(moves[last].object->chunks[moves[last].index].length);
                last++;
            }

            if (first == last)
            {
                drop();
                return;
            }

            copy(first);
        }

        void copy(std::size_t index)
        {
            if (index == last)
            {
                point();
                return;
            }

            const Segment &source = *candidates[current].segment;
            Move &move = candidates[current].moves[index];
            const Location &from = move.object->chunks[move.index];

            move.to = from;

            // The segment gets no more bytes, its size is what it was when it was chosen
            if (from.length > source.size || from.offset > source.size - from.length)
            {
                loop->next_tick([self = shared_from_this(), index] { self->copy(index + 1); });
                return;
            }

            auto bytes = std::make_shared<std::string>(kChunkHeader + from.length, '\0');
            auto file = std::make_shared<File>(*loop, source.file.fd(), false);

            file->read(from.offset, std::span<char>(bytes->data() + kChunkHeader, from.length), [self = shared_from_this(), file, bytes, from, index](IoResult read)
            {
                // A chunk that can't be read stays where it is, a reader will find the same problem there
                if (!read || *read != from.length || seal_chunk(*bytes) != from.crc)
                {
                    self->copy(index + 1);
                    return;
                }

                self->engine->allocate(*self->loop, bytes->size(), kKeeperShare, [self, bytes, from, index](std::expected<Allocation, Error> allocation)
                {
                    if (!allocation)
                    {
                        self->finish(std::unexpected(allocation.error()));
                        return;
                    }

                    auto target = std::make_shared<File>(*self->loop, allocation->segment->file.fd(), false);

                    target->write(allocation->offset, *bytes, [self, target, bytes, from, index, allocation = *allocation](IoResult written)
                    {
                        if (!written)
                        {
                            self->finish(std::unexpected(is_full(written.error()) ? Error::NoSpace : Error::Io));
                            return;
                        }

                        self->candidates[self->current].moves[index].to = {allocation.segment->id, allocation.offset + kChunkHeader, from.length, from.crc};
                        self->leases.push_back(allocation.lease);
                        self->generation = self->engine->mark_written(allocation.segment->id);
                        self->copy(index + 1);
                    });
                });
            });
        }

        // The copies are on the disk before any object points to them
        void point()
        {
            engine->sync_data(*loop, generation, [self = shared_from_this()](std::expected<void, Error> synced)
            {
                if (!synced)
                {
                    self->finish(std::unexpected(synced.error()));
                    return;
                }

                Encoder entries;
                uint32_t count = 0;

                for (std::size_t index = self->first; index < self->last; index++)
                {
                    Move &move = self->candidates[self->current].moves[index];
                    const Location &from = move.object->chunks[move.index];

                    if (move.to == from)
                    {
                        continue;
                    }

                    entries.text(move.object->info.bucket);
                    entries.text(move.object->info.key);
                    entries.u64(move.object->info.sequence);
                    entries.u32(move.index);
                    encode_chunks(entries, {from, move.to});
                    move.object.reset();
                    count++;
                }

                if (count == 0)
                {
                    self->next_batch();
                    return;
                }

                Encoder payload;

                payload.u32(count);
                payload.bytes().append(entries.bytes());

                self->engine->commit(*self->loop, RecordType::Relocate, std::move(payload.bytes()), nullptr, nullptr, [self](std::expected<void, Error> done)
                {
                    if (!done)
                    {
                        self->finish(std::unexpected(done.error()));
                        return;
                    }

                    self->leases.clear();
                    self->next_batch();
                });
            });
        }

        // A segment nothing points to anymore goes away, a reader that still has it open keeps reading
        void drop()
        {
            std::shared_ptr<Segment> segment = candidates[current].segment;
            uint64_t end = 0;
            bool empty = false;

            {
                std::scoped_lock lock(engine->mutex_);

                empty = segment->live == 0 && segment->leases == 0 && segment->upload_refs == 0 && segment != engine->current_;
                end = engine->log_position_;

                if (empty)
                {
                    engine->segments_.erase(segment->id);
                }
            }

            candidates[current].moves = {};
            current++;

            if (!empty)
            {
                next_candidate();
                return;
            }

            // The record that let go of its last bytes can still be in the air, a crash before it is on the disk would bring the object back
            engine->request_log_sync(*loop, end, [self = shared_from_this(), segment](std::expected<void, Error> synced)
            {
                if (!synced)
                {
                    self->finish(std::unexpected(synced.error()));
                    return;
                }

                tsunagi::fs::remove(*self->loop, segment->path, [self, segment](tsunagi::fs::DoneResult)
                {
                    self->result.segments++;
                    self->result.freed_bytes += segment->size;
                    self->next_candidate();
                });
            });
        }

        void sync_names()
        {
            if (result.segments == 0)
            {
                finish(short_of_room ? std::expected<CompactResult, Error>(std::unexpected(Error::NoSpace)) : result);
                return;
            }

            sync_folder(*loop, *engine->data_folder_, [self = shared_from_this()](bool ok)
            {
                self->finish(ok ? std::expected<CompactResult, Error>(self->result) : std::unexpected(Error::Io));
            });
        }
    };
} // namespace kura::detail

/**
 * Rewrite segments that are mostly garbage
 */
void Engine::compact(tsunagi::Loop &loop, double live_below, Callback<CompactResult> callback)
{
    auto task = std::make_shared<CompactTask>();

    task->loop = &loop;
    task->engine = shared_from_this();
    task->callback = std::move(callback);

    // The parts of an upload that nobody goes on with hold their segments
    abort_uploads(loop, old_uploads(), [task, live_below] { task->start(live_below); });
}
