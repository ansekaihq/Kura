#include "engine.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

/**
 * Usings
 */
using kura::Callback;
using kura::DoneCallback;
using kura::Error;
using kura::ObjectInfo;
using kura::ObjectReader;
using kura::ObjectWriter;
using kura::detail::Allocation;
using kura::detail::Location;
using kura::detail::Object;
using kura::detail::Part;
using kura::detail::ReaderCore;
using kura::detail::WriterCore;
using tsunagi::fs::File;
using tsunagi::fs::IoResult;

/**
 * Constants
 */
constexpr uint64_t kWriterShare = 1; // A writer leaves the whole reserve free

namespace
{
    std::unexpected<Error> fail(Error error)
    {
        return std::unexpected(error);
    }

    // Make room for more bytes, a chunk takes the memory of a full one only once it holds half of it
    void grow(std::string &chunk, std::size_t more, std::size_t full)
    {
        std::size_t needed = chunk.size() + more;

        if (needed <= chunk.capacity())
        {
            return;
        }

        std::size_t wanted = std::max(needed, chunk.capacity() * 2);
        std::string bigger;

        bigger.reserve(wanted > full / 2 ? std::max(needed, full) : wanted);
        bigger.append(chunk);
        chunk.swap(bigger);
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

    std::size_t capacity = engine->options().chunk_size;

    if (!chunk)
    {
        chunk = std::make_shared<std::string>(kChunkHeader, '\0');
    }

    // A full chunk goes to the disk first, the rest of the bytes wait for that
    while (!bytes.empty())
    {
        std::size_t used = chunk->size() - kChunkHeader;
        std::size_t taken = std::min(bytes.size(), capacity - used);

        grow(*chunk, taken, chunk_space(capacity));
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
 * Send the chunk to the disk, the next bytes start a new one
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

    grow(*bytes, blocks_size(length), 0);

    uint32_t crc = seal_chunk(*bytes);

    // The bytes live in the callbacks, a writer that is dropped meanwhile doesn't free them under the kernel
    engine->allocate(*loop, bytes->size(), kWriterShare, [self = shared_from_this(), bytes, length, crc, done](std::expected<Allocation, Error> allocation)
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

        self->file = std::make_unique<File>(*self->loop, allocation->segment->file.fd(), false);
        self->file->write(allocation->offset, *bytes, [self, bytes, length, crc, done, allocation = *allocation](IoResult written)
        {
            self->file.reset();

            if (self->dropped)
            {
                return;
            }

            if (!written)
            {
                done(is_full(written.error()) ? Error::NoSpace : Error::Io);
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

    // It only goes forward, the chunks before the position are done
    while (index < object->chunks.size() && position - start >= object->chunks[index].length)
    {
        start += object->chunks[index].length;
        index++;
    }

    // The size and the chunks were compared before the reader was made, nothing past them is ever read
    if (index == object->chunks.size())
    {
        callback(fail(Error::Corrupt));
        return;
    }

    uint64_t inside = position - start;

    if (cache && inside >= cache_from && inside - cache_from < cache->size())
    {
        std::size_t count = static_cast<std::size_t>(std::min<uint64_t>({buffer.size(), cache->size() - (inside - cache_from), end - position}));

        std::memcpy(buffer.data(), cache->data() + (inside - cache_from), count);
        position += count;

        // A reader that waits for a slow peer keeps no bytes that nobody asks for again
        if (position == end || inside + count == object->chunks[index].length)
        {
            cache.reset();
        }

        callback(count);
        return;
    }

    busy = true;

    load([self = shared_from_this(), buffer, callback](std::optional<Error> problem)
    {
        self->busy = false;

        if (self->dropped)
        {
            return;
        }

        if (problem)
        {
            callback(fail(*problem));
            return;
        }

        self->read(buffer, callback);
    });
}

/**
 * Fill the cache for the position
 */
void ReaderCore::load(std::function<void(std::optional<Error>)> done)
{
    uint64_t length = object->chunks[index].length;
    uint64_t from = position - start;
    uint64_t to = std::min(end - start, length);

    cache.reset();

    // Most of a chunk is read as one piece under one checksum, a small part of it costs only the blocks it touches
    if (blocks_size(length) == 0 || to - from > length / 2)
    {
        load_chunk(std::move(done));
        return;
    }

    load_blocks(from, to, std::move(done));
}

/**
 * Fill the cache with the whole chunk
 */
void ReaderCore::load_chunk(std::function<void(std::optional<Error>)> done)
{
    fetch(0, object->chunks[index].length, [self = shared_from_this(), done](std::expected<Bytes, Error> bytes)
    {
        if (!bytes)
        {
            done(bytes.error());
            return;
        }

        if (!*bytes || crc32c(**bytes) != self->object->chunks[self->index].crc)
        {
            done(Error::Corrupt);
            return;
        }

        self->cache = std::move(*bytes);
        self->cache_from = 0;
        done(std::nullopt);
    });
}

/**
 * Fill the cache with the blocks that hold a part of the chunk
 */
void ReaderCore::load_blocks(uint64_t from, uint64_t to, std::function<void(std::optional<Error>)> done)
{
    std::size_t length = object->chunks[index].length;

    fetch(length, blocks_size(length), [self = shared_from_this(), from, to, length, done](std::expected<Bytes, Error> behind)
    {
        const Location &chunk = self->object->chunks[self->index];
        std::vector<uint32_t> sums = behind && *behind ? decode_blocks(**behind, length, chunk.crc) : std::vector<uint32_t>();

        // A chunk of an older version has only the checksum of all its bytes
        if (sums.empty())
        {
            self->load_chunk(done);
            return;
        }

        std::size_t first = static_cast<std::size_t>(from) / kBlockSize * kBlockSize;
        std::size_t last = std::min((static_cast<std::size_t>(to) + kBlockSize - 1) / kBlockSize * kBlockSize, length);

        self->fetch(first, last - first, [self, first, sums, done](std::expected<Bytes, Error> bytes)
        {
            if (!bytes)
            {
                done(bytes.error());
                return;
            }

            if (!*bytes)
            {
                done(Error::Corrupt);
                return;
            }

            std::string_view left = **bytes;

            for (std::size_t block = first / kBlockSize; !left.empty(); block++)
            {
                std::string_view piece = left.substr(0, kBlockSize);

                if (crc32c(piece) != sums[block])
                {
                    done(Error::Corrupt);
                    return;
                }

                left.remove_prefix(piece.size());
            }

            self->cache = std::move(*bytes);
            self->cache_from = first;
            done(std::nullopt);
        });
    });
}

/**
 * Read bytes of the current chunk or behind it
 */
void ReaderCore::fetch(uint64_t from, std::size_t size, Callback<Bytes> done)
{
    const Location &chunk = object->chunks[index];
    auto bytes = std::make_shared<std::string>(size, '\0');

    file = std::make_unique<File>(*loop, segments.at(chunk.segment)->file.fd(), false);
    file->read(chunk.offset + from, *bytes, [self = shared_from_this(), bytes, done](IoResult read)
    {
        self->file.reset();

        // Nobody waits for the rest of the steps
        if (self->dropped)
        {
            return;
        }

        if (!read)
        {
            done(fail(Error::Io));
            return;
        }

        done(*read == bytes->size() ? bytes : nullptr);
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
const ObjectInfo &ObjectReader::info() const { return core_->object->info; }
uint64_t ObjectReader::remaining() const { return core_->end - core_->position; }

/**
 * Fill the buffer
 */
void ObjectReader::read(std::span<char> buffer, Callback<std::size_t> callback)
{
    core_->read(buffer, std::move(callback));
}
