#include "engine.hpp"

#include "encoding.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

/**
 * Usings
 */
using kakuhou::Callback;
using kakuhou::DoneCallback;
using kakuhou::Error;
using kakuhou::ObjectInfo;
using kakuhou::ObjectReader;
using kakuhou::ObjectWriter;
using kakuhou::detail::Allocation;
using kakuhou::detail::Encoder;
using kakuhou::detail::Location;
using kakuhou::detail::Object;
using kakuhou::detail::Part;
using kakuhou::detail::ReaderCore;
using kakuhou::detail::WriterCore;
using kagune::fs::File;
using kagune::fs::IoResult;

/**
 * Constants
 */
constexpr uint32_t kChunkMagic = 0x3148484b; // KKH1

namespace
{
    std::unexpected<Error> fail(Error error)
    {
        return std::unexpected(error);
    }

    std::shared_ptr<std::string> new_chunk(std::size_t capacity)
    {
        auto chunk = std::make_shared<std::string>(kakuhou::detail::kChunkHeader, '\0');

        chunk->reserve(kakuhou::detail::kChunkHeader + capacity);

        return chunk;
    }
} // namespace

/**
 * Add bytes
 */
void WriterCore::write(std::string_view bytes, DoneCallback callback)
{
    if (dropped)
    {
        return;
    }

    if (busy || finished)
    {
        callback(fail(finished ? Error::Finished : Error::Busy));
        return;
    }

    if (bytes.size() > engine->options().max_object_size - size)
    {
        callback(fail(Error::TooLarge));
        return;
    }

    if (!chunk)
    {
        chunk = new_chunk(engine->options().chunk_size);
    }

    std::size_t capacity = engine->options().chunk_size;

    // A full chunk goes to the disk first, the rest of the bytes wait for that
    while (!bytes.empty())
    {
        std::size_t used = chunk->size() - kChunkHeader;
        std::size_t taken = std::min(bytes.size(), capacity - used);

        chunk->append(bytes.data(), taken);
        hash.update(std::string_view(bytes.data(), taken));
        size += taken;
        bytes.remove_prefix(taken);

        if (chunk->size() - kChunkHeader == capacity)
        {
            busy = true;

            flush([self = shared_from_this(), rest = bytes, callback](std::optional<Error> problem)
            {
                self->busy = false;

                if (problem)
                {
                    self->finished = true;
                    callback(fail(*problem));
                    return;
                }

                self->write(rest, callback);
            });

            return;
        }
    }

    callback({});
}

/**
 * Send the chunk to the disk, the writer takes a new one at once
 */
void WriterCore::flush(std::function<void(std::optional<Error>)> done)
{
    std::size_t length = chunk ? chunk->size() - kChunkHeader : 0;

    if (length == 0)
    {
        done(std::nullopt);
        return;
    }

    auto bytes = std::move(chunk);
    uint32_t crc = crc32c(std::string_view(*bytes).substr(kChunkHeader));
    Encoder header;

    header.u32(kChunkMagic);
    header.u32(static_cast<uint32_t>(length));
    header.u32(crc);
    std::memcpy(bytes->data(), header.bytes().data(), kChunkHeader);

    chunk = new_chunk(engine->options().chunk_size);

    // The bytes live in the callbacks, a writer that is dropped meanwhile doesn't free them under the kernel
    engine->allocate(*loop, bytes->size(), [self = shared_from_this(), bytes, length, crc, done](std::expected<Allocation, Error> allocation)
    {
        if (self->dropped)
        {
            return;
        }

        if (!allocation)
        {
            done(allocation.error());
            return;
        }

        auto file = std::make_shared<File>(*self->loop, allocation->segment->file.fd(), false);

        file->write(allocation->offset, *bytes, [self, file, bytes, length, crc, done, allocation = *allocation](IoResult written)
        {
            if (self->dropped)
            {
                return;
            }

            if (!written)
            {
                done(Error::Io);
                return;
            }

            self->leases.push_back(allocation.lease);
            self->chunks.push_back({allocation.segment->id, allocation.offset + kChunkHeader, static_cast<uint32_t>(length), crc});

            // Only a single small chunk can ride in the log record
            self->inline_chunk = self->chunks.size() == 1 && length <= kInlineLimit && self->upload.empty() ? bytes : nullptr;
            self->generation = self->engine->mark_written(allocation.segment->id);
            done(std::nullopt);
        });
    });
}

/**
 * Make the object visible
 */
void WriterCore::finish(Callback<ObjectInfo> callback)
{
    if (dropped)
    {
        return;
    }

    if (busy || finished)
    {
        callback(fail(finished ? Error::Finished : Error::Busy));
        return;
    }

    busy = true;
    finished = true;

    auto self = shared_from_this();

    flush([self, callback](std::optional<Error> problem)
    {
        if (problem)
        {
            self->busy = false;
            callback(fail(*problem));
            return;
        }

        // The chunks reach the disk before the record that points to them, a small object carries its chunk in the record instead
        self->engine->sync_data(*self->loop, self->inline_chunk ? 0 : self->generation, [self, callback](std::expected<void, Error> synced)
        {
            if (self->dropped)
            {
                return;
            }

            if (!synced)
            {
                self->busy = false;
                callback(fail(synced.error()));
                return;
            }

            auto digest = self->hash.finish();

            auto answer = [self, callback](std::expected<ObjectInfo, Error> result)
            {
                self->busy = false;
                self->leases.clear();

                if (!self->dropped)
                {
                    callback(std::move(result));
                }
            };

            if (!self->upload.empty())
            {
                Part part;

                part.size = self->size;
                part.hash = digest;
                part.chunks = self->chunks;
                self->engine->commit_part(*self->loop, self->upload, self->number, std::move(part), answer);
                return;
            }

            Object object;

            object.info.bucket = self->bucket;
            object.info.key = self->key;
            object.info.size = self->size;
            object.info.etag = to_hex(digest.data(), digest.size());
            object.info.content_type = self->options.content_type;
            object.info.metadata = self->options.metadata;
            object.info.created_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            object.chunks = self->chunks;
            self->engine->commit_put(*self->loop, std::move(object), answer, self->inline_chunk);
        });
    });
}

/**
 * Fill the buffer
 */
void ReaderCore::read(std::span<char> buffer, Callback<std::size_t> callback)
{
    if (dropped)
    {
        return;
    }

    if (busy)
    {
        callback(fail(Error::Busy));
        return;
    }

    if (position >= end || buffer.empty())
    {
        callback(std::size_t(0));
        return;
    }

    std::size_t index = static_cast<std::size_t>(std::upper_bound(starts.begin(), starts.end(), position) - starts.begin()) - 1;

    if (index == cached)
    {
        uint64_t inside = position - starts[index];
        std::size_t count = static_cast<std::size_t>(std::min<uint64_t>({buffer.size(), chunks[index].length - inside, end - position}));

        std::memcpy(buffer.data(), cache->data() + inside, count);
        position += count;
        callback(count);
        return;
    }

    // A whole chunk is read, its checksum covers all of it
    const Location &chunk = chunks[index];
    auto bytes = std::make_shared<std::string>(chunk.length, '\0');
    auto file = std::make_shared<File>(*loop, segments[index]->file.fd(), false);

    busy = true;

    file->read(chunk.offset, *bytes, [self = shared_from_this(), file, bytes, index, buffer, callback](IoResult read)
    {
        self->busy = false;

        if (self->dropped)
        {
            return;
        }

        if (!read)
        {
            callback(fail(Error::Io));
            return;
        }

        if (*read != bytes->size() || crc32c(*bytes) != self->chunks[index].crc)
        {
            callback(fail(Error::Corrupt));
            return;
        }

        self->cache = bytes;
        self->cached = index;
        self->read(buffer, callback);
    });
}

ObjectWriter::ObjectWriter(std::shared_ptr<detail::WriterCore> core) : core_(std::move(core))
{
}

ObjectWriter::ObjectWriter(ObjectWriter &&other) noexcept = default;

ObjectWriter &ObjectWriter::operator=(ObjectWriter &&other) noexcept
{
    if (this != &other)
    {
        if (core_)
        {
            core_->dropped = true;
        }

        core_ = std::move(other.core_);
    }

    return *this;
}

ObjectWriter::~ObjectWriter()
{
    if (core_)
    {
        core_->dropped = true;
    }
}

/**
 * Add bytes
 */
void ObjectWriter::write(std::string_view bytes, DoneCallback callback)
{
    core_->write(bytes, std::move(callback));
}

/**
 * Make the object visible
 */
void ObjectWriter::finish(Callback<ObjectInfo> callback)
{
    core_->finish(std::move(callback));
}

ObjectReader::ObjectReader(std::shared_ptr<detail::ReaderCore> core) : core_(std::move(core))
{
}

ObjectReader::ObjectReader(ObjectReader &&other) noexcept = default;

ObjectReader &ObjectReader::operator=(ObjectReader &&other) noexcept
{
    if (this != &other)
    {
        if (core_)
        {
            core_->dropped = true;
        }

        core_ = std::move(other.core_);
    }

    return *this;
}

ObjectReader::~ObjectReader()
{
    if (core_)
    {
        core_->dropped = true;
    }
}

/**
 * Getters
 */
const ObjectInfo &ObjectReader::info() const { return core_->info; }
uint64_t ObjectReader::remaining() const { return core_->end - core_->position; }

/**
 * Fill the buffer
 */
void ObjectReader::read(std::span<char> buffer, Callback<std::size_t> callback)
{
    core_->read(buffer, std::move(callback));
}
