#include "support.hpp"

#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <random>
#include <sstream>
#include <utility>
#include <vector>

namespace
{
    std::vector<std::pair<const char *, kura::test::TestFunction>> &tests()
    {
        static std::vector<std::pair<const char *, kura::test::TestFunction>> list;

        return list;
    }

    constexpr int kLanes = 12;
    constexpr const char *kLaneBucket = "lanes";

    // Small ones ride in the log, big ones have chunks of their own
    std::string bytes_of(uint64_t version)
    {
        return kura::test::pattern(static_cast<std::size_t>(version % 3 == 0 ? version * 7919 % 150000 : version * 31 % 3000), version);
    }

    // One call after the other, on a few keys that no other lane has
    class Lane
    {
    public:
        Lane(tsunagi::Loop &loop, kura::Store &store, int out, int number, uint64_t &version, unsigned seed)
            : loop_(loop), store_(store), out_(out), number_(number), version_(version), random_(seed * 1000 + static_cast<unsigned>(number))
        {
        }

        void next()
        {
            auto action = random_() % 20;

            key_ = std::to_string(number_) + "/" + std::to_string(random_() % 6);
            mine_ = action < 4 ? 0 : version_++;
            dprintf(out_, "I %s %llu\n", key_.c_str(), static_cast<unsigned long long>(mine_));

            if (action < 4)
            {
                store_.remove(loop_, kLaneBucket, key_, [this](std::expected<void, kura::Error> removed) { answer(removed.has_value()); });
            }
            else if (action < 16)
            {
                store_.put_bytes(loop_, kLaneBucket, key_, bytes_of(mine_), {}, [this](std::expected<kura::ObjectInfo, kura::Error> info) { answer(info.has_value()); });
            }
            else
            {
                upload();
            }
        }

    private:
        void answer(bool ok)
        {
            // A call that was refused changed nothing, only what is behind a failed disk does and no test here has one
            dprintf(out_, "%c %s %llu\n", ok ? 'P' : 'N', key_.c_str(), static_cast<unsigned long long>(mine_));
            next();
        }

        // The same bytes in two parts, the first one is sent twice
        void upload()
        {
            store_.begin_upload(loop_, kLaneBucket, key_, {}, [this](std::expected<std::string, kura::Error> id)
            {
                KURA_CHECK(id.has_value());

                std::string whole = bytes_of(mine_);

                part(*id, 1, "sent again", [this, id = *id, whole]
                {
                    part(id, 1, whole.substr(0, whole.size() / 2), [this, id, whole]
                    {
                        part(id, 2, whole.substr(whole.size() / 2), [this, id]
                        {
                            store_.complete_upload(loop_, id, {1, 2}, [this](std::expected<kura::ObjectInfo, kura::Error> info) { answer(info.has_value()); });
                        });
                    });
                });
            });
        }

        void part(const std::string &id, uint32_t number, std::string bytes, std::function<void()> then)
        {
            auto writer = std::make_shared<kura::ObjectWriter>(std::move(*store_.put_part(loop_, id, number)));
            auto held = std::make_shared<std::string>(std::move(bytes));

            writer->write(*held, [writer, held, then](std::expected<void, kura::Error> written)
            {
                KURA_CHECK(written.has_value());
                writer->finish([writer, then](std::expected<kura::ObjectInfo, kura::Error> info)
                {
                    KURA_CHECK(info.has_value());
                    then();
                });
            });
        }

        tsunagi::Loop &loop_;
        kura::Store &store_;
        int out_;
        int number_;
        uint64_t &version_;
        std::mt19937 random_;
        std::string key_;
        uint64_t mine_ = 0;
    };
} // namespace

kura::test::Registration::Registration(const char *name, TestFunction function)
{
    tests().emplace_back(name, function);
}

kura::test::TempFolder::TempFolder(const std::string &base)
{
    std::string pattern = base + "/kura_XXXXXX";
    KURA_CHECK(::mkdtemp(pattern.data()) != nullptr);
    path_ = pattern;
}

kura::test::TempFolder::~TempFolder()
{
    std::filesystem::remove_all(path_);
}

const std::string &kura::test::TempFolder::path() const
{
    return path_;
}

void kura::test::drive(tsunagi::Loop &loop, const bool &done)
{
    // A post from another loop doesn't keep a loop alive, the timer does
    tsunagi::Timer keep(loop);

    keep.every(std::chrono::milliseconds(1), [] {});

    while (!done)
    {
        loop.wait();
    }
}

std::shared_ptr<kura::Store> kura::test::open_store(tsunagi::Loop &loop, Options options)
{
    auto store = wait<std::shared_ptr<Store>>(loop, [&](Callback<std::shared_ptr<Store>> done) { Store::open(loop, options, done); });

    KURA_CHECK(store.has_value());

    return *store;
}

kura::ObjectInfo kura::test::put(tsunagi::Loop &loop, Store &store, const std::string &bucket, const std::string &key, const std::string &bytes, PutOptions options)
{
    auto info = wait<ObjectInfo>(loop, [&](Callback<ObjectInfo> done) { store.put_bytes(loop, bucket, key, bytes, options, done); });

    KURA_CHECK(info.has_value());

    return *info;
}

std::expected<kura::ObjectInfo, kura::Error> kura::test::put_part(tsunagi::Loop &loop, Store &store, const std::string &upload, uint32_t number, const std::string &bytes)
{
    auto writer = store.put_part(loop, upload, number);

    if (!writer)
    {
        return std::unexpected(writer.error());
    }

    auto written = wait<void>(loop, [&](DoneCallback done) { writer->write(bytes, done); });

    if (!written)
    {
        return std::unexpected(written.error());
    }

    return wait<ObjectInfo>(loop, [&](Callback<ObjectInfo> done) { writer->finish(done); });
}

std::expected<std::string, kura::Error> kura::test::read(tsunagi::Loop &loop, Store &store, const std::string &bucket, const std::string &key, std::optional<Range> range, std::size_t piece)
{
    auto reader = store.get(loop, bucket, key, range);

    if (!reader)
    {
        return std::unexpected(reader.error());
    }

    std::string bytes;
    std::string buffer(piece, '\0');

    while (true)
    {
        auto count = wait<std::size_t>(loop, [&](Callback<std::size_t> done) { reader->read(buffer, done); });

        if (!count)
        {
            return std::unexpected(count.error());
        }

        if (*count == 0)
        {
            return bytes;
        }

        bytes.append(buffer, 0, *count);
    }
}

std::string kura::test::pattern(std::size_t size, uint64_t seed)
{
    std::string bytes(size, '\0');
    uint64_t state = seed * 0x9e3779b97f4a7c15ull + 1;

    for (char &byte : bytes)
    {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        byte = static_cast<char>(state);
    }

    return bytes;
}

void kura::test::run_lanes(const Options &options, int out, uint64_t first_version, unsigned seed)
{
    tsunagi::Loop loop({.entries = 256});
    auto store = open_store(loop, options);
    uint64_t version = first_version;

    if (store->buckets().empty())
    {
        (void)wait<void>(loop, [&](DoneCallback done) { store->create_bucket(loop, kLaneBucket, done); });
    }

    std::vector<std::unique_ptr<Lane>> lanes;

    for (int number = 0; number < kLanes; number++)
    {
        lanes.push_back(std::make_unique<Lane>(loop, *store, out, number, version, seed));
        lanes.back()->next();
    }

    std::function<void()> snapshots = [&] { store->snapshot(loop, [&](std::expected<void, Error>) { snapshots(); }); };
    std::function<void()> compactions;
    tsunagi::Timer pause(loop);

    compactions = [&]
    {
        store->compact(loop, 0.7, [&](std::expected<CompactResult, Error>) { pause.after(std::chrono::milliseconds(5), [&] { compactions(); }); });
    };

    snapshots();
    compactions();

    bool never = false;

    drive(loop, never);
    std::_Exit(0);
}

void kura::test::LaneBook::read(int in)
{
    std::string lines;
    char buffer[4096];
    ssize_t count = 0;

    while ((count = ::read(in, buffer, sizeof(buffer))) > 0)
    {
        lines.append(buffer, static_cast<std::size_t>(count));
    }

    // A half line never counts
    std::istringstream stream(lines.substr(0, lines.rfind('\n') + 1));
    std::string kind;
    std::string key;
    uint64_t version = 0;

    unsure_.clear();

    while (stream >> kind >> key >> version)
    {
        next_version_ = std::max(next_version_, version + 1);

        if (kind == "I")
        {
            unsure_[key] = version;
            continue;
        }

        unsure_.erase(key);

        if (kind == "P")
        {
            kept_[key] = version;
            answers_++;
        }
    }
}

void kura::test::LaneBook::check(tsunagi::Loop &loop, Store &store)
{
    for (const auto &[key, version] : unsure_)
    {
        kept_.emplace(key, 0);
    }

    for (auto &[key, version] : kept_)
    {
        auto bytes = kura::test::read(loop, store, kLaneBucket, key);
        auto holds = [&](uint64_t wanted)
        {
            return wanted == 0 ? !bytes && (bytes.error() == Error::NotFound || bytes.error() == Error::BucketNotFound) : bytes && *bytes == bytes_of(wanted);
        };
        auto open_call = unsure_.find(key);

        if (holds(version))
        {
            continue;
        }

        if (open_call == unsure_.end() || !holds(open_call->second))
        {
            std::fprintf(stderr, "key %s wanted %llu: %s\n", key.c_str(), static_cast<unsigned long long>(version), bytes ? "other bytes" : describe(bytes.error()));
            KURA_CHECK(false);
        }

        // The next round starts from what is on the disk
        version = open_call->second;
    }

    // Nothing else is there, and everything is whole
    if (auto page = store.list(kLaneBucket))
    {
        for (const ObjectInfo &object : page->objects)
        {
            KURA_CHECK(kept_.contains(object.key) && kura::test::read(loop, store, kLaneBucket, object.key)->size() == object.size);
        }
    }
}

uint64_t kura::test::LaneBook::next_version() const
{
    return next_version_;
}

uint64_t kura::test::LaneBook::answers() const
{
    return answers_;
}

int main()
{
    // A hang under a debugger stops here, so the stacks show where it waits
    if (const char *seconds = std::getenv("KURA_WATCHDOG"))
    {
        ::alarm(static_cast<unsigned>(std::atoi(seconds)));
    }

    for (const auto &[name, function] : tests())
    {
        std::fprintf(stderr, "%s\n", name);
        function();
    }

    std::fprintf(stderr, "%zu tests passed\n", tests().size());

    return 0;
}
