#include "engine.hpp"

#include "encoding.hpp"

#include "tsunagi/core/timer.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <condition_variable>
#include <filesystem>
#include <random>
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
using kura::detail::Allocation;
using kura::detail::Decoder;
using kura::detail::Encoder;
using kura::detail::Engine;
using kura::detail::Lease;
using kura::detail::Location;
using kura::detail::LogFile;
using kura::detail::Object;
using kura::detail::Part;
using kura::detail::RecordType;
using kura::detail::Relocation;
using kura::detail::Segment;
using kura::detail::SyncState;
using kura::detail::Upload;
using tsunagi::fs::File;
using tsunagi::fs::IoResult;

/**
 * Constants
 */
constexpr uint32_t kSnapshotMagic = 0x53484b4b; // KKHS
constexpr uint32_t kSnapshotVersion = 1;
constexpr std::size_t kRecordHeader = 8;  // Length and checksum
constexpr std::size_t kRecordPrefix = 9;  // Type and sequence, the checksum covers them
constexpr std::size_t kMaxKeySize = 1024;
constexpr std::size_t kMaxMetadataSize = 2048;
constexpr int kLogTries = 60;                                  // A record of the log that can't be written is tried this many times more,
constexpr std::chrono::seconds kLogRetryEvery(1);              // a second apart, then the store stops taking changes until it opens again
constexpr uint32_t kChunkMagic = 0x3148484b; // KKH1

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

Engine::Engine(Options options) : options_(std::move(options))
{
    std::mutex ready_mutex;
    std::condition_variable ready;
    tsunagi::Loop *started = nullptr;

    sync_thread_ = std::thread([&]
    {
        tsunagi::Loop loop({.entries = 64});

        // A post doesn't keep run() going, the timer does
        tsunagi::Timer keep(loop);

        keep.every(std::chrono::hours(1), [] {});

        // The notify stays under the lock, the constructor and its locals can't be gone before it
        {
            std::scoped_lock lock(ready_mutex);
            started = &loop;
            ready.notify_one();
        }

        loop.run();
    });

    std::unique_lock lock(ready_mutex);

    ready.wait(lock, [&] { return started != nullptr; });
    sync_loop_ = started;
}

/**
 * Destructor
 */
Engine::~Engine()
{
    tsunagi::Loop *loop = sync_loop_;

    loop->post([loop] { loop->stop(); });

    // The last owner can be a callback of a sync round, a thread can't wait for itself
    if (sync_thread_.get_id() == std::this_thread::get_id())
    {
        sync_thread_.detach();
        return;
    }

    sync_thread_.join();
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

        segment->second->live += static_cast<uint64_t>(sign * static_cast<int64_t>(chunk.length + kChunkHeader));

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

    while (changes_.size() > options_.kept_changes)
    {
        changes_floor_ = changes_.front().sequence;
        changes_.pop_front();
    }
}

/**
 * Change the memory by a record
 */
void Engine::apply(RecordType type, uint64_t sequence, std::string_view payload)
{
    Decoder in(payload);

    switch (type)
    {
    case RecordType::CreateBucket:
    {
        std::string name = in.text();

        buckets_[name];
        remember(ChangeKind::CreateBucket, sequence, name, "");
        break;
    }
    case RecordType::DropBucket:
    {
        std::string name = in.text();

        buckets_.erase(name);
        remember(ChangeKind::DropBucket, sequence, name, "");
        break;
    }
    case RecordType::Put:
    {
        put_object(decode_object(in), sequence);
        break;
    }
    case RecordType::PutInline:
    {
        Object object = decode_object(in);
        std::string chunk = in.text();

        if (replaying_ && object.chunks.size() == 1 && chunk.size() == object.chunks.front().length + kChunkHeader)
        {
            repairs_.push_back({object.chunks.front().segment, object.chunks.front().offset - kChunkHeader, std::move(chunk)});
        }

        put_object(std::move(object), sequence);
        break;
    }
    case RecordType::Delete:
    {
        std::string bucket_name = in.text();
        std::string key = in.text();
        auto bucket = buckets_.find(bucket_name);

        if (bucket == buckets_.end())
        {
            break;
        }

        if (auto old = bucket->second.find(key); old != bucket->second.end())
        {
            count_chunks(old->second.chunks, -1, false);
            bucket->second.erase(old);
            remember(ChangeKind::Delete, sequence, bucket_name, key);
        }

        break;
    }
    case RecordType::BeginUpload:
    {
        std::string id = in.text();
        Upload upload;

        upload.bucket = in.text();
        upload.key = in.text();
        upload.options = decode_options(in);
        uploads_.insert_or_assign(id, std::move(upload));
        break;
    }
    case RecordType::PutPart:
    {
        std::string id = in.text();
        uint32_t number = in.u32();
        Part part = decode_part(in);
        auto upload = uploads_.find(id);

        if (upload == uploads_.end())
        {
            break;
        }

        if (auto old = upload->second.parts.find(number); old != upload->second.parts.end())
        {
            count_chunks(old->second.chunks, -1, true);
        }

        count_chunks(part.chunks, 1, true);
        upload->second.parts.insert_or_assign(number, std::move(part));
        break;
    }
    case RecordType::AbortUpload:
    {
        auto upload = uploads_.find(in.text());

        if (upload == uploads_.end())
        {
            break;
        }

        for (const auto &[number, part] : upload->second.parts)
        {
            count_chunks(part.chunks, -1, true);
        }

        uploads_.erase(upload);
        break;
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
        auto upload = uploads_.find(id);
        auto bucket = buckets_.find(object.info.bucket);

        if (upload == uploads_.end() || bucket == buckets_.end())
        {
            break;
        }

        // A log broken before a part was written ends its replay there, a later log can name the part anyway: the object stays out, the store opens
        if (!std::ranges::all_of(numbers, [&](uint32_t number) { return upload->second.parts.contains(number); }))
        {
            break;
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

        object.info.sequence = sequence;

        if (auto old = bucket->second.find(object.info.key); old != bucket->second.end())
        {
            count_chunks(old->second.chunks, -1, false);
        }

        count_chunks(object.chunks, 1, false);
        uploads_.erase(upload);
        remember(ChangeKind::Put, sequence, object.info.bucket, object.info.key);
        bucket->second.insert_or_assign(object.info.key, std::move(object));
        break;
    }
    case RecordType::Relocate:
    {
        for (uint32_t count = in.u32(); count > 0 && in.ok(); count--)
        {
            std::string bucket_name = in.text();
            std::string key = in.text();
            uint64_t version = in.u64();
            uint32_t index = in.u32();
            std::vector<Location> pair = decode_chunks(in);
            auto bucket = buckets_.find(bucket_name);

            if (pair.size() != 2 || bucket == buckets_.end())
            {
                continue;
            }

            auto object = bucket->second.find(key);

            // A newer version wrote other chunks, the copy is garbage now
            if (object == bucket->second.end() || object->second.info.sequence != version || index >= object->second.chunks.size() ||
                object->second.chunks[index] != pair[0])
            {
                continue;
            }

            count_chunks({pair[0]}, -1, false);
            count_chunks({pair[1]}, 1, false);
            object->second.chunks[index] = pair[1];
        }

        break;
    }
    }
}

/**
 * Put an object in the memory, the old version gives its bytes back
 */
void Engine::put_object(Object object, uint64_t sequence)
{
    auto bucket = buckets_.find(object.info.bucket);

    if (bucket == buckets_.end())
    {
        return;
    }

    object.info.sequence = sequence;

    if (auto old = bucket->second.find(object.info.key); old != bucket->second.end())
    {
        count_chunks(old->second.chunks, -1, false);
    }

    count_chunks(object.chunks, 1, false);
    remember(ChangeKind::Put, sequence, object.info.bucket, object.info.key);
    bucket->second.insert_or_assign(object.info.key, std::move(object));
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
            log_since_snapshot_ += record->size() - inline_bytes + inline_bytes / kInlineWeight;
        }
    }

    // A callback can call the engine again, so none runs under the lock
    if (refused)
    {
        callback(fail(*refused));
        return;
    }

    auto job = std::make_shared<LogWrite>();

    job->file = std::make_shared<File>(loop, log->file.fd(), false);
    job->record = std::move(record);
    job->log = std::move(log);
    job->file_offset = file_offset;
    job->start = start;
    job->end = end;
    job->loop = &loop;
    job->callback = std::move(callback);

    write_log(std::move(job));
}

/**
 * Write a record of the log
 */
void Engine::write_log(std::shared_ptr<LogWrite> job)
{
    auto self = shared_from_this();

    job->file->write(job->file_offset, *job->record, [self, job](IoResult written) { self->logged(job, written.has_value()); });
}

/**
 * What came of a write of the log
 */
void Engine::logged(std::shared_ptr<LogWrite> job, bool written)
{
    tsunagi::Loop &loop = *job->loop;
    bool again = false;

    {
        std::scoped_lock lock(mutex_);

        // A full disk frees up: the record goes again to its place, the ones after it stay unanswered until it is there,
        // a restart could never read past a hole in the log
        if (!written && job->tries < kLogTries)
        {
            stalled_ += job->tries == 0 ? 1 : 0;
            job->tries++;
            log_retries_.insert(job);
            again = true;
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
            if (!written)
            {
                broken_ = true;
            }
        }
    }

    if (again)
    {
        if (!job->timer)
        {
            job->timer = std::make_unique<tsunagi::Timer>(loop);
        }

        std::weak_ptr<Engine> engine = weak_from_this();
        std::weak_ptr<LogWrite> waiting = job;

        job->timer->after(kLogRetryEvery, [engine, waiting]
        {
            auto self = engine.lock();
            auto job = waiting.lock();

            if (self && job)
            {
                self->write_log(job);
            }
        });

        return;
    }

    if (!written)
    {
        // Records after the hole would be lost at a restart, none of them is answered as kept
        finish_sync(log_sync_, loop, 0, true);
        job->callback(fail(Error::Io));
        return;
    }

    auto self = shared_from_this();

    request_log_sync(loop, job->end, [self, &loop, callback = job->callback](std::expected<void, Error> synced)
    {
        callback(synced);

        if (synced)
        {
            self->maybe_snapshot(loop);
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

    {
        std::scoped_lock lock(mutex_);

        durable = log_sync_.durable >= end;
        broken = !durable && broken_;

        if (!durable && !broken)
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
    if (broken)
    {
        callback(fail(Error::Io));
        return;
    }

    if (start)
    {
        auto self = shared_from_this();

        sync_loop_->post([self] { self->run_log_sync(*self->sync_loop_); });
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

        sync_loop_->post([self] { self->run_data_sync(*self->sync_loop_); });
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
    std::vector<kura::detail::SyncWaiter> ready;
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

    for (auto &waiter : ready)
    {
        auto callback = std::move(waiter.callback);

        run_on(waiter.loop, &loop, [callback, failed] { callback(failed ? std::expected<void, Error>(fail(Error::Io)) : std::expected<void, Error>()); });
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
void Engine::allocate(tsunagi::Loop &loop, uint64_t bytes, Callback<Allocation> callback)
{
    std::optional<Allocation> allocation;
    bool start = false;

    {
        std::scoped_lock lock(mutex_);

        if (current_ && current_->size + bytes <= options_.segment_size)
        {
            // Built in place, a temporary lease would let its segment go in its destructor
            allocation = Allocation{current_, current_->size, std::shared_ptr<Lease>(new Lease{shared_from_this(), current_})};
            current_->size += bytes;
            current_->leases++;
        }
        else
        {
            auto self = shared_from_this();

            room_waiters_.emplace_back(&loop, [self, &loop, bytes, callback](bool ok)
            {
                if (!ok)
                {
                    callback(fail(Error::Io));
                    return;
                }

                self->allocate(loop, bytes, callback);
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
        sync_folder(loop, *self->data_folder_, [self, segment, answer](bool ok)
        {
            if (ok)
            {
                std::scoped_lock lock(self->mutex_);

                self->segments_.emplace(segment->id, segment);
                self->current_ = segment;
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

        sync_folder(loop, *self->log_folder_, [self, log, done](bool ok)
        {
            if (ok)
            {
                std::scoped_lock lock(self->mutex_);

                self->logs_.push_back(log);
                self->log_ = log;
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
        return buckets_.contains(name) ? std::optional(Error::BucketExists) : std::nullopt;
    }, nullptr, std::move(callback));
}

/**
 * Drop a bucket
 */
void Engine::drop_bucket(tsunagi::Loop &loop, std::string name, DoneCallback callback)
{
    Encoder payload;

    payload.text(name);

    commit(loop, RecordType::DropBucket, std::move(payload.bytes()), [this, name]() -> std::optional<Error>
    {
        auto bucket = buckets_.find(name);

        if (bucket == buckets_.end())
        {
            return Error::BucketNotFound;
        }

        return bucket->second.empty() ? std::nullopt : std::optional(Error::BucketNotEmpty);
    }, nullptr, std::move(callback));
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
    if (number == 0)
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
    }, [this, result, bucket, key] { *result = buckets_.at(bucket).at(key).info; }, [result, callback](std::expected<void, Error> done)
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

    commit(loop, RecordType::PutPart, std::move(payload.bytes()), [this, upload]() -> std::optional<Error>
    {
        return uploads_.contains(upload) ? std::nullopt : std::optional(Error::UploadNotFound);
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
 * Start reading an object
 */
std::expected<kura::ObjectReader, Error> Engine::get(tsunagi::Loop &loop, std::string_view bucket_name, std::string_view key, std::optional<Range> range)
{
    auto core = std::make_shared<ReaderCore>();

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

        core->info = object->second.info;
        core->chunks = object->second.chunks;

        uint64_t start = 0;

        for (const Location &chunk : core->chunks)
        {
            auto segment = segments_.find(chunk.segment);

            if (segment == segments_.end())
            {
                return fail(Error::Corrupt);
            }

            core->starts.push_back(start);
            core->segments.push_back(segment->second);
            start += chunk.length;
        }
    }

    core->end = core->info.size;

    if (range)
    {
        if (range->offset > core->info.size || range->length > core->info.size - range->offset)
        {
            return fail(Error::InvalidRange);
        }

        core->position = range->offset;
        core->end = range->offset + range->length;
    }

    core->engine = shared_from_this();
    core->loop = &loop;

    return ObjectReader(std::move(core));
}

/**
 * Get what is known about an object
 */
std::expected<ObjectInfo, Error> Engine::head(std::string_view bucket_name, std::string_view key) const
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

    return object->second.info;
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
    std::scoped_lock lock(mutex_);

    auto bucket = buckets_.find(bucket_name);

    if (bucket == buckets_.end())
    {
        return fail(Error::BucketNotFound);
    }

    ListPage page;
    auto object = after.empty() ? bucket->second.lower_bound(prefix) : bucket->second.upper_bound(after);

    if (!after.empty() && after < prefix)
    {
        object = bucket->second.lower_bound(prefix);
    }

    for (; object != bucket->second.end() && object->first.starts_with(prefix); ++object)
    {
        if (page.objects.size() == limit)
        {
            page.next = page.objects.back().key;
            break;
        }

        page.objects.push_back(object->second.info);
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

    std::string id = random_id();
    Encoder payload;

    payload.text(id);
    payload.text(bucket);
    payload.text(key);
    encode_options(payload, options);

    commit(loop, RecordType::BeginUpload, std::move(payload.bytes()), [this, bucket]() -> std::optional<Error>
    {
        return buckets_.contains(bucket) ? std::nullopt : std::optional(Error::BucketNotFound);
    }, nullptr, [id, callback](std::expected<void, Error> done)
    {
        if (!done)
        {
            callback(fail(done.error()));
            return;
        }

        callback(id);
    });
}

/**
 * Join the parts into one object
 */
void Engine::complete_upload(tsunagi::Loop &loop, std::string upload_id, std::vector<uint32_t> numbers, Callback<ObjectInfo> callback)
{
    Object object;
    std::optional<Error> refused;

    {
        std::scoped_lock lock(mutex_);

        auto upload = uploads_.find(upload_id);
        std::set<uint32_t> seen;
        Sha256 hash;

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
            hash.update(std::string_view(reinterpret_cast<const char *>(part->second.hash.data()), part->second.hash.size()));
        }

        if (!refused)
        {
            auto digest = hash.finish();

            object.info.bucket = upload->second.bucket;
            object.info.key = upload->second.key;
            object.info.etag = to_hex(digest.data(), digest.size()) + "-" + std::to_string(numbers.size());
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

    // The parts can change between the check above and the commit, so the commit checks again under its lock
    commit(loop, RecordType::CompleteUpload, std::move(payload.bytes()), [this, upload_id, numbers, bucket]() -> std::optional<Error>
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

        for (uint32_t number : numbers)
        {
            if (!upload->second.parts.contains(number))
            {
                return Error::InvalidPart;
            }
        }

        return std::nullopt;
    }, [this, result, bucket, key] { *result = buckets_.at(bucket).at(key).info; }, [result, callback](std::expected<void, Error> done)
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

    std::vector<Change> found;

    for (const Change &change : changes_)
    {
        if (change.sequence > after)
        {
            if (found.size() == limit)
            {
                break;
            }

            found.push_back(change);
        }
    }

    return found;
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

    for (const auto &[name, objects] : buckets_)
    {
        stats.objects += objects.size();

        for (const auto &[key, object] : objects)
        {
            stats.bytes += object.info.size;
        }
    }

    for (const auto &[id, segment] : segments_)
    {
        stats.disk_bytes += segment->size;
    }

    return stats;
}

/**
 * Write everything in memory as one file
 */
std::string Engine::encode_snapshot() const
{
    Encoder out;

    out.u32(kSnapshotMagic);
    out.u32(kSnapshotVersion);
    out.u64(sequence_);
    out.u64(changes_floor_);
    out.u32(next_segment_);
    out.u32(static_cast<uint32_t>(buckets_.size()));

    for (const auto &[name, objects] : buckets_)
    {
        out.text(name);
        out.u64(objects.size());

        for (const auto &[key, object] : objects)
        {
            encode_object(out, object);
            out.u64(object.info.sequence);
        }
    }

    out.u32(static_cast<uint32_t>(uploads_.size()));

    for (const auto &[id, upload] : uploads_)
    {
        out.text(id);
        out.text(upload.bucket);
        out.text(upload.key);
        encode_options(out, upload.options);
        out.u32(static_cast<uint32_t>(upload.parts.size()));

        for (const auto &[number, part] : upload.parts)
        {
            out.u32(number);
            encode_part(out, part);
        }
    }

    out.u32(crc32c(out.bytes()));

    return std::move(out.bytes());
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

    for (uint32_t count = in.u32(); count > 0 && in.ok(); count--)
    {
        auto &objects = buckets_[in.text()];

        for (uint64_t left = in.u64(); left > 0 && in.ok(); left--)
        {
            Object object = decode_object(in);

            object.info.sequence = in.u64();
            count_chunks(object.chunks, 1, false);
            objects.insert_or_assign(object.info.key, std::move(object));
        }
    }

    for (uint32_t count = in.u32(); count > 0 && in.ok(); count--)
    {
        std::string id = in.text();
        Upload upload;

        upload.bucket = in.text();
        upload.key = in.text();
        upload.options = decode_options(in);

        for (uint32_t parts = in.u32(); parts > 0 && in.ok(); parts--)
        {
            uint32_t number = in.u32();
            Part part = decode_part(in);

            count_chunks(part.chunks, 1, true);
            upload.parts.insert_or_assign(number, std::move(part));
        }

        uploads_.insert_or_assign(id, std::move(upload));
    }

    return in.ok() && in.done();
}

/**
 * Apply the records of a log, a torn record at the end stops the replay
 */
void Engine::replay(std::string_view bytes, LogFile &log)
{
    std::size_t position = 0;

    replaying_ = true;

    while (bytes.size() - position >= kRecordHeader + kRecordPrefix)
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
            apply(type, sequence, body.substr(kRecordPrefix));
            sequence_ = sequence;
        }

        log.last_sequence = std::max(log.last_sequence, sequence);
        position += kRecordHeader + length;
    }

    replaying_ = false;
}

/**
 * Take a snapshot when the log grew enough
 */
void Engine::maybe_snapshot(tsunagi::Loop &loop)
{
    {
        std::scoped_lock lock(mutex_);

        if (snapshotting_ || log_since_snapshot_ < options_.snapshot_after)
        {
            return;
        }
    }

    snapshot(loop, [](std::expected<void, Error>) {});
}

/**
 * Replace the log with a snapshot
 */
void Engine::snapshot(tsunagi::Loop &loop, DoneCallback callback)
{
    bool busy = false;
    bool broken = false;

    {
        std::scoped_lock lock(mutex_);

        broken = broken_;
        busy = !broken && snapshotting_;
        snapshotting_ = snapshotting_ || !broken;
    }

    // The memory holds changes the disk may have lost, a snapshot would keep them and drop the logs: the next start reads only what the disk has
    if (broken)
    {
        callback(fail(Error::Io));
        return;
    }

    // The running snapshot keeps its flag, this call only leaves
    if (busy)
    {
        callback(fail(Error::Busy));
        return;
    }

    auto self = shared_from_this();

    auto finish = [self, callback](std::expected<void, Error> result)
    {
        {
            std::scoped_lock lock(self->mutex_);

            self->snapshotting_ = false;
        }

        callback(result);
    };

    // New records go to a new log first, so every old log is covered by the snapshot
    open_log(loop, [self, &loop, finish](bool ok)
    {
        if (!ok)
        {
            finish(fail(Error::Io));
            return;
        }

        auto bytes = std::make_shared<std::string>();
        uint64_t covered = 0;
        uint64_t generation = 0;

        {
            std::scoped_lock lock(self->mutex_);

            *bytes = self->encode_snapshot();
            covered = self->sequence_;
            generation = self->written_generation_;
            self->log_since_snapshot_ = 0;
        }

        std::string temporary = self->options_.path + "/snapshot.tmp";

        // A small object may only be safe in the log so far, its segment reaches the disk before the logs can go
        self->sync_data(loop, generation, [self, &loop, bytes, covered, temporary, finish](std::expected<void, Error> synced)
        {
            if (!synced)
            {
                finish(fail(Error::Io));
                return;
            }

            File::open(loop, temporary, {.read = true, .write = true, .create = true, .truncate = true}, [self, &loop, bytes, covered, temporary, finish](tsunagi::fs::OpenResult opened)
            {
                if (!opened)
                {
                    finish(fail(Error::Io));
                    return;
                }

                auto file = std::make_shared<File>(std::move(*opened));

                file->write(0, *bytes, [self, &loop, file, bytes, covered, temporary, finish](IoResult written)
                {
                    if (!written)
                    {
                        finish(fail(Error::Io));
                        return;
                    }

                    file->sync([self, &loop, file, covered, temporary, finish](tsunagi::fs::DoneResult synced)
                    {
                        if (!synced)
                        {
                            finish(fail(Error::Io));
                            return;
                        }

                        // The rename swaps the old snapshot for the new one in one step
                        tsunagi::fs::rename(loop, temporary, self->options_.path + "/snapshot", [self, &loop, covered, finish](tsunagi::fs::DoneResult renamed)
                        {
                            if (!renamed)
                            {
                                finish(fail(Error::Io));
                                return;
                            }

                            sync_folder(loop, *self->root_folder_, [self, &loop, covered, finish](bool ok)
                            {
                                if (!ok)
                                {
                                    finish(fail(Error::Io));
                                    return;
                                }

                                std::vector<std::shared_ptr<LogFile>> old;

                                {
                                    std::scoped_lock lock(self->mutex_);

                                    self->snapshot_sequence_ = covered;

                                    auto split = std::ranges::partition(self->logs_, [&](const auto &log) { return log == self->log_ || log->last_sequence > covered; });

                                    old.assign(split.begin(), split.end());
                                    self->logs_.erase(split.begin(), split.end());
                                }

                                for (const auto &log : old)
                                {
                                    tsunagi::fs::remove(loop, log->path, [](tsunagi::fs::DoneResult) {});
                                }

                                finish({});
                            });
                        });
                    });
                });
            });
        });
    });
}

namespace kura::detail
{
    // Copies the live chunks out of mostly empty segments, then points the objects to the copies in one record
    struct CompactTask : std::enable_shared_from_this<CompactTask>
    {
        struct Move
        {
            std::string bucket;
            std::string key;
            uint64_t sequence;
            uint32_t index;
            Location from;
            std::shared_ptr<Segment> source;
            Location to = {};
        };

        tsunagi::Loop *loop;
        std::shared_ptr<Engine> engine;
        Callback<CompactResult> callback;
        std::vector<std::shared_ptr<Segment>> candidates;
        std::vector<Move> moves;
        std::vector<std::shared_ptr<Lease>> leases;
        uint64_t generation = 0;

        void finish(std::expected<CompactResult, Error> result)
        {
            {
                std::scoped_lock lock(engine->mutex_);

                engine->compacting_ = false;
            }

            auto finished = std::move(callback);
            finished(result);
        }

        void copy(std::size_t index)
        {
            if (index == moves.size())
            {
                point();
                return;
            }

            Move &move = moves[index];
            auto bytes = std::make_shared<std::string>(kChunkHeader + move.from.length, '\0');
            auto file = std::make_shared<File>(*loop, move.source->file.fd(), false);

            file->read(move.from.offset, std::span<char>(bytes->data() + kChunkHeader, move.from.length), [self = shared_from_this(), file, bytes, index](IoResult read)
            {
                Move &move = self->moves[index];

                // A chunk that can't be read stays where it is, a reader will find the same problem there
                if (!read || *read != move.from.length || crc32c(std::string_view(bytes->data() + kChunkHeader, move.from.length)) != move.from.crc)
                {
                    move.to = move.from;
                    self->copy(index + 1);
                    return;
                }

                Encoder header;

                header.u32(kChunkMagic);
                header.u32(move.from.length);
                header.u32(move.from.crc);
                std::copy(header.bytes().begin(), header.bytes().end(), bytes->begin());

                self->engine->allocate(*self->loop, bytes->size(), [self, bytes, index](std::expected<Allocation, Error> allocation)
                {
                    if (!allocation)
                    {
                        self->finish(std::unexpected(allocation.error()));
                        return;
                    }

                    auto target = std::make_shared<File>(*self->loop, allocation->segment->file.fd(), false);

                    target->write(allocation->offset, *bytes, [self, target, bytes, index, allocation = *allocation](IoResult written)
                    {
                        if (!written)
                        {
                            self->finish(std::unexpected(Error::Io));
                            return;
                        }

                        Move &move = self->moves[index];

                        move.to = {allocation.segment->id, allocation.offset + kChunkHeader, move.from.length, move.from.crc};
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

                Encoder payload;
                uint32_t count = 0;

                for (const Move &move : self->moves)
                {
                    count += move.to == move.from ? 0 : 1;
                }

                if (count == 0)
                {
                    self->drop();
                    return;
                }

                payload.u32(count);

                for (const Move &move : self->moves)
                {
                    if (move.to == move.from)
                    {
                        continue;
                    }

                    payload.text(move.bucket);
                    payload.text(move.key);
                    payload.u64(move.sequence);
                    payload.u32(move.index);
                    encode_chunks(payload, {move.from, move.to});
                }

                self->engine->commit(*self->loop, RecordType::Relocate, std::move(payload.bytes()), nullptr, nullptr, [self](std::expected<void, Error> done)
                {
                    if (!done)
                    {
                        self->finish(std::unexpected(done.error()));
                        return;
                    }

                    self->drop();
                });
            });
        }

        // A segment nothing points to anymore goes away, a reader that still has it open keeps reading
        void drop()
        {
            leases.clear();

            std::vector<std::shared_ptr<Segment>> removed;
            CompactResult result;

            {
                std::scoped_lock lock(engine->mutex_);

                for (const auto &segment : candidates)
                {
                    if (segment->live == 0 && segment->leases == 0 && segment->upload_refs == 0 && segment != engine->current_)
                    {
                        engine->segments_.erase(segment->id);
                        removed.push_back(segment);
                        result.segments++;
                        result.freed_bytes += segment->size;
                    }
                }
            }

            remove(std::move(removed), 0, result);
        }

        void remove(std::vector<std::shared_ptr<Segment>> removed, std::size_t index, CompactResult result)
        {
            if (index == removed.size())
            {
                sync_folder(*loop, *engine->data_folder_, [self = shared_from_this(), result](bool ok) { self->finish(ok ? std::expected<CompactResult, Error>(result) : std::unexpected(Error::Io)); });
                return;
            }

            std::string path = removed[index]->path;

            tsunagi::fs::remove(*loop, path, [self = shared_from_this(), removed, index, result](tsunagi::fs::DoneResult) { self->remove(removed, index + 1, result); });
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

    std::optional<Error> refused;

    {
        std::scoped_lock lock(mutex_);

        if (compacting_ || broken_)
        {
            refused = compacting_ ? Error::Busy : Error::Io;
        }
        else
        {
            choose(*task, live_below);
            compacting_ = true;
        }
    }

    if (refused)
    {
        task->callback(fail(*refused));
        return;
    }

    task->copy(0);
}

/**
 * Pick the segments to compact, the caller holds the lock
 */
void Engine::choose(CompactTask &task, double live_below)
{
    std::set<uint32_t> chosen;

    // A segment that a writer or an upload still uses can't move, its bytes aren't counted as live yet
    for (const auto &[id, segment] : segments_)
    {
        if (segment != current_ && segment->size > 0 && segment->leases == 0 && segment->upload_refs == 0 &&
            static_cast<double>(segment->live) < static_cast<double>(segment->size) * live_below)
        {
            chosen.insert(id);
            task.candidates.push_back(segment);
        }
    }

    for (const auto &[name, objects] : buckets_)
    {
        for (const auto &[key, object] : objects)
        {
            for (uint32_t index = 0; index < object.chunks.size(); index++)
            {
                if (chosen.contains(object.chunks[index].segment))
                {
                    task.moves.push_back({name, key, object.info.sequence, index, object.chunks[index], segments_.at(object.chunks[index].segment)});
                }
            }
        }
    }
}
