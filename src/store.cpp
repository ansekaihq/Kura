#include "engine.hpp"

#include <utility>

/**
 * Usings
 */
using kura::Callback;
using kura::DoneCallback;
using kura::Error;
using kura::ObjectInfo;
using kura::Store;

/**
 * Get the name of an error
 */
const char *kura::describe(Error error)
{
    switch (error)
    {
    case Error::NotFound:
        return "not found";
    case Error::BucketNotFound:
        return "bucket not found";
    case Error::BucketExists:
        return "bucket exists";
    case Error::BucketNotEmpty:
        return "bucket not empty";
    case Error::InvalidName:
        return "invalid name";
    case Error::InvalidRange:
        return "invalid range";
    case Error::TooLarge:
        return "too large";
    case Error::UploadNotFound:
        return "upload not found";
    case Error::InvalidPart:
        return "invalid part";
    case Error::TooOld:
        return "too old";
    case Error::Corrupt:
        return "corrupt";
    case Error::Io:
        return "io";
    case Error::Finished:
        return "finished";
    case Error::Busy:
        return "busy";
    case Error::NoSpace:
        return "no space";
    case Error::TooMany:
        return "too many";
    }

    return "unknown";
}

Store::Store(std::shared_ptr<detail::Engine> engine) : engine_(std::move(engine))
{
}

Store::~Store()
{
    engine_->close();
}

/**
 * Open the store
 */
void Store::open(tsunagi::Loop &loop, Options options, Callback<std::shared_ptr<Store>> callback)
{
    detail::Engine::open(loop, std::move(options), [callback](std::expected<std::shared_ptr<detail::Engine>, Error> engine)
    {
        if (!engine)
        {
            callback(std::unexpected(engine.error()));
            return;
        }

        callback(std::shared_ptr<Store>(new Store(std::move(*engine))));
    });
}

void Store::create_bucket(tsunagi::Loop &loop, std::string_view name, DoneCallback callback)
{
    engine_->create_bucket(loop, std::string(name), std::move(callback));
}

void Store::drop_bucket(tsunagi::Loop &loop, std::string_view name, DoneCallback callback)
{
    engine_->drop_bucket(loop, std::string(name), std::move(callback));
}

std::vector<std::string> Store::buckets() const
{
    return engine_->buckets();
}

std::expected<kura::ObjectWriter, Error> Store::put(tsunagi::Loop &loop, std::string_view bucket, std::string_view key, PutOptions options)
{
    return engine_->put(loop, std::string(bucket), std::string(key), std::move(options));
}

/**
 * Write an object that is already in memory
 */
void Store::put_bytes(tsunagi::Loop &loop, std::string_view bucket, std::string_view key, std::string bytes, PutOptions options, Callback<ObjectInfo> callback)
{
    auto writer = put(loop, bucket, key, std::move(options));

    if (!writer)
    {
        callback(std::unexpected(writer.error()));
        return;
    }

    // The writer and the bytes live in the callbacks until the end
    auto held = std::make_shared<ObjectWriter>(std::move(*writer));
    auto data = std::make_shared<std::string>(std::move(bytes));

    held->write(*data, [held, data, callback](std::expected<void, Error> written)
    {
        if (!written)
        {
            callback(std::unexpected(written.error()));
            return;
        }

        held->finish([held, data, callback](std::expected<ObjectInfo, Error> info) { callback(std::move(info)); });
    });
}

std::expected<kura::ObjectReader, Error> Store::get(tsunagi::Loop &loop, std::string_view bucket, std::string_view key, std::optional<Range> range) const
{
    return engine_->get(loop, bucket, key, range);
}

std::expected<ObjectInfo, Error> Store::head(std::string_view bucket, std::string_view key) const
{
    return engine_->head(bucket, key);
}

void Store::remove(tsunagi::Loop &loop, std::string_view bucket, std::string_view key, DoneCallback callback)
{
    engine_->remove(loop, std::string(bucket), std::string(key), std::move(callback));
}

std::expected<kura::ListPage, Error> Store::list(std::string_view bucket, std::string_view prefix, std::string_view after, std::size_t limit) const
{
    return engine_->list(bucket, prefix, after, limit);
}

void Store::begin_upload(tsunagi::Loop &loop, std::string_view bucket, std::string_view key, PutOptions options, Callback<std::string> callback)
{
    engine_->begin_upload(loop, std::string(bucket), std::string(key), std::move(options), std::move(callback));
}

std::expected<kura::UploadInfo, Error> Store::find_upload(std::string_view upload) const
{
    return engine_->find_upload(upload);
}

std::vector<kura::UploadInfo> Store::uploads(std::string_view bucket) const
{
    return engine_->uploads(bucket);
}

std::expected<kura::ObjectWriter, Error> Store::put_part(tsunagi::Loop &loop, std::string_view upload, uint32_t number)
{
    return engine_->put_part(loop, std::string(upload), number);
}

void Store::complete_upload(tsunagi::Loop &loop, std::string_view upload, std::vector<uint32_t> parts, Callback<ObjectInfo> callback)
{
    engine_->complete_upload(loop, std::string(upload), std::move(parts), std::move(callback));
}

void Store::abort_upload(tsunagi::Loop &loop, std::string_view upload, DoneCallback callback)
{
    engine_->abort_upload(loop, std::string(upload), std::move(callback));
}

std::expected<std::vector<kura::Change>, Error> Store::changes(uint64_t after, std::size_t limit) const
{
    return engine_->changes(after, limit);
}

void Store::compact(tsunagi::Loop &loop, double live_below, Callback<CompactResult> callback)
{
    engine_->compact(loop, live_below, std::move(callback));
}

void Store::snapshot(tsunagi::Loop &loop, DoneCallback callback)
{
    engine_->snapshot(loop, std::move(callback));
}

kura::Stats Store::stats() const
{
    return engine_->stats();
}
