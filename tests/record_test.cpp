#include "encoding.hpp"
#include "engine.hpp"
#include "support.hpp"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <vector>

using tsunagi::Loop;
using tsunagi::LoopOptions;
using kura::Callback;
using kura::Error;
using kura::ObjectInfo;
using kura::Options;
using kura::Store;
using kura::detail::Decoder;
using kura::detail::Encoder;
using kura::detail::Location;
using kura::detail::RecordType;
using kura::test::open_store;
using kura::test::pattern;
using kura::test::put;
using kura::test::read;
using kura::test::TempFolder;
using kura::test::wait;

namespace
{
    constexpr LoopOptions kLoop{.entries = 256, .buffer_count = 16, .buffer_size = 2048};
    constexpr const char *kFirstLog = "/log/0000000000000001.log";

    Options quick(const std::string &path)
    {
        return {.path = path, .chunk_size = 64 * 1024, .segment_size = 1024 * 1024, .sync = false};
    }

    // A record as the store writes it: length, checksum, type, sequence, payload
    std::string record(uint8_t type, uint64_t sequence, std::string_view payload)
    {
        Encoder body;
        Encoder whole;

        body.u8(type);
        body.u64(sequence);
        body.bytes().append(payload);
        whole.u32(static_cast<uint32_t>(body.bytes().size()));
        whole.u32(kura::detail::crc32c(body.bytes()));
        whole.bytes().append(body.bytes());

        return whole.bytes();
    }

    std::string put_payload(uint64_t size, const std::vector<Location> &chunks)
    {
        Encoder out;

        out.text("saves");
        out.text("bad");
        out.u64(size);
        out.text("etag");
        out.text("text/plain");
        out.u32(0);
        out.u64(1);
        out.u32(static_cast<uint32_t>(chunks.size()));

        for (const Location &chunk : chunks)
        {
            out.u32(chunk.segment);
            out.u64(chunk.offset);
            out.u32(chunk.length);
            out.u32(chunk.crc);
        }

        return out.bytes();
    }

    // A folder with one bucket and one object, and one more record at the end of its log
    void make_store(const std::string &path, uint8_t type, const std::string &payload)
    {
        {
            Loop loop(kLoop);
            auto store = open_store(loop, quick(path));

            KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->create_bucket(loop, "saves", done); }).has_value());
            put(loop, *store, "saves", "good", pattern(5000, 1));
        }

        std::ofstream(path + kFirstLog, std::ios::app | std::ios::binary) << record(type, 3, payload);
    }

    std::expected<std::shared_ptr<Store>, Error> open(Loop &loop, const std::string &path)
    {
        return wait<std::shared_ptr<Store>>(loop, [&](Callback<std::shared_ptr<Store>> done) { Store::open(loop, quick(path), done); });
    }

    std::string slurp(const std::string &path)
    {
        std::ifstream file(path, std::ios::binary);

        return std::string(std::istreambuf_iterator<char>(file), {});
    }
} // namespace

KURA_TEST(an_object_that_does_not_fit_its_chunks_is_corrupt)
{
    auto put_type = static_cast<uint8_t>(RecordType::Put);
    std::vector<Location> one = {{1, 12, 5000, kura::detail::crc32c(pattern(5000, 1))}};

    struct Case
    {
        uint64_t size;
        std::vector<Location> chunks;
    };

    std::vector<Case> cases = {
        {5001, one},                         // More than its chunk
        {4999, one},                         // Less
        {10, {}},                            // Bytes but no chunk
        {4000000000, {{1, 12, 4000000000, 0}}}, // Longer than its segment
        {100, {{1, 1 << 30, 100, 0}}},       // Behind the end of its segment
        {100, {{77, 12, 100, 0}}},           // In a segment that isn't there
        {5000, {{1, 12, 5000, 0}}},          // In place, the checksum is another
    };

    for (const Case &entry : cases)
    {
        TempFolder folder;
        Loop loop(kLoop);

        make_store(folder.path(), put_type, put_payload(entry.size, entry.chunks));

        // The store opens with everything else, only this object can't be read
        auto store = open(loop, folder.path());

        KURA_CHECK(store.has_value());
        KURA_CHECK(*read(loop, **store, "saves", "good") == pattern(5000, 1));
        KURA_CHECK((*store)->head("saves", "bad")->size == entry.size);
        KURA_CHECK(read(loop, **store, "saves", "bad").error() == Error::Corrupt);
        KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { (*store)->remove(loop, "saves", "bad", done); }).has_value());
        KURA_CHECK(wait<kura::CompactResult>(loop, [&](Callback<kura::CompactResult> done) { (*store)->compact(loop, 1.0, done); }).has_value());
        KURA_CHECK(*read(loop, **store, "saves", "good") == pattern(5000, 1));
    }
}

KURA_TEST(a_record_that_no_store_wrote_stops_the_open)
{
    std::string whole = put_payload(5000, {{1, 12, 5000, 0}});
    Encoder riding;

    // The chunk of a small object, it says it begins before its segment
    riding.bytes().append(put_payload(5, {{1, 3, 5, 0}}));
    riding.text(std::string(17, 'x'));

    std::vector<std::pair<uint8_t, std::string>> cases = {
        {3, whole.substr(0, whole.size() - 1)}, // Ends too early
        {3, put_payload(5, {{1, 3, 5, 0}})},    // Begins before its segment
        {10, riding.bytes()},
        {3, put_payload(5, {{1, UINT64_MAX - 2, 5, 0}})}, // Its end is past the last number
        {3, put_payload(0, {{1, 12, 0, 0}})},             // A chunk of nothing
        {3, put_payload(5, {{UINT32_MAX, 12, 5, 0}})},    // No segment has a number after this one
        {99, whole},                                      // A kind of record there never was
        {9, std::string("\xff\xff\xff\xff", 4)},          // Four billion moves and not one of them
    };

    for (const auto &[type, payload] : cases)
    {
        TempFolder folder;
        Loop loop(kLoop);

        make_store(folder.path(), type, payload);

        auto store = open(loop, folder.path());

        KURA_CHECK(!store.has_value() && store.error() == Error::Corrupt);
    }
}

KURA_TEST(changed_records_never_break_the_process)
{
    TempFolder origin;
    std::mt19937 random(3);

    {
        Loop loop(kLoop);
        auto store = open_store(loop, quick(origin.path()));

        KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->create_bucket(loop, "saves", done); }).has_value());
        KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->create_bucket(loop, "other", done); }).has_value());

        for (int index = 0; index < 12; index++)
        {
            put(loop, *store, "saves", "k" + std::to_string(index % 8), pattern(index % 3 == 0 ? 90000 : 200, static_cast<uint64_t>(index)), {"a/b", {{"n", "v"}}});
        }

        auto upload = *wait<std::string>(loop, [&](Callback<std::string> done) { store->begin_upload(loop, "saves", "joined", {}, done); });

        KURA_CHECK(kura::test::put_part(loop, *store, upload, 1, pattern(700, 1)).has_value());
        KURA_CHECK(kura::test::put_part(loop, *store, upload, 2, pattern(70000, 2)).has_value());
        KURA_CHECK(wait<ObjectInfo>(loop, [&](Callback<ObjectInfo> done) { store->complete_upload(loop, upload, {1, 2}, done); }).has_value());
        KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->remove(loop, "saves", "k1", done); }).has_value());
        KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->drop_bucket(loop, "other", done); }).has_value());
    }

    std::string log = slurp(origin.path() + kFirstLog);
    std::vector<std::string> bodies;

    for (std::size_t position = 0; position + 8 <= log.size();)
    {
        uint32_t length = Decoder(std::string_view(log).substr(position, 4)).u32();

        bodies.push_back(log.substr(position + 8, length));
        position += 8 + length;
    }

    KURA_CHECK(bodies.size() > 15);

    int opened = 0;
    int refused = 0;

    // One record gets other bytes and a checksum that fits them, the store opens without harm or says that it is corrupt
    for (int round = 0; round < 400; round++)
    {
        TempFolder folder;
        Loop loop(kLoop);
        std::vector<std::string> changed = bodies;
        std::string &body = changed[random() % changed.size()];

        for (std::size_t count = random() % 4 + 1; count > 0; count--)
        {
            // The first bytes hold the lengths and places, further back there are only the bytes of small objects
            std::size_t place = random() % std::min<std::size_t>(body.size(), 260);

            switch (random() % 4)
            {
            case 0:
                body[place] = static_cast<char>(random());
                break;
            case 1:
                body[place] = static_cast<char>(body[place] ^ (1 << random() % 8));
                break;
            case 2:
                body[place] = random() % 2 == 0 ? '\0' : '\xff';
                break;
            default:
                body.resize(body.size() - random() % (body.size() - 8));
                break;
            }
        }

        std::filesystem::copy(origin.path(), folder.path(), std::filesystem::copy_options::recursive);

        std::ofstream file(folder.path() + kFirstLog, std::ios::binary | std::ios::trunc);

        for (const std::string &entry : changed)
        {
            Encoder header;

            header.u32(static_cast<uint32_t>(entry.size()));
            header.u32(kura::detail::crc32c(entry));
            file << header.bytes() << entry;
        }

        file.close();

        auto store = open(loop, folder.path());

        if (!store)
        {
            refused++;
            continue;
        }

        opened++;

        for (const std::string &bucket : (*store)->buckets())
        {
            for (const ObjectInfo &object : (*store)->list(bucket)->objects)
            {
                (void)read(loop, **store, bucket, object.key);
            }
        }

        (void)wait<kura::CompactResult>(loop, [&](Callback<kura::CompactResult> done) { (*store)->compact(loop, 0.9, done); });
        (void)wait<void>(loop, [&](kura::DoneCallback done) { (*store)->snapshot(loop, done); });
    }

    std::fprintf(stderr, "%d opened, %d refused\n", opened, refused);
    KURA_CHECK(opened > 50 && refused > 50);
}

// The last record of a log that isn't the last log: nothing whole comes behind it in its file, the next log starts with a number too high
KURA_TEST(a_record_missing_between_two_logs_is_counted)
{
    TempFolder folder;

    auto session = [&folder](int from, int to)
    {
        Loop loop(kLoop);
        auto store = open_store(loop, quick(folder.path()));

        KURA_CHECK(store->stats().unread_records == 0);

        if (from == 0)
        {
            KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->create_bucket(loop, "saves", done); }).has_value());
        }

        for (int index = from; index < to; index++)
        {
            put(loop, *store, "saves", "k" + std::to_string(index), pattern(300, static_cast<uint64_t>(index)));
        }
    };

    session(0, 4);
    session(4, 4); // Leaves an empty log
    session(4, 6);
    session(6, 7);

    std::string log = slurp(folder.path() + kFirstLog);

    log[log.size() - 20] = static_cast<char>(log[log.size() - 20] ^ 1);
    std::ofstream(folder.path() + kFirstLog, std::ios::binary | std::ios::trunc) << log;

    {
        Loop loop(kLoop);
        auto store = open(loop, folder.path());

        KURA_CHECK(store.has_value() && (*store)->stats().unread_records == 1 && (*store)->stats().objects == 6);
        KURA_CHECK(*read(loop, **store, "saves", "k6") == pattern(300, 6));
        KURA_CHECK(wait<kura::CompactResult>(loop, [&](Callback<kura::CompactResult> done) { (*store)->compact(loop, 0.9, done); }).error() == Error::Corrupt);
        (void)wait<void>(loop, [&](kura::DoneCallback done) { (*store)->snapshot(loop, done); });
    }

    // The snapshot takes the place of the logs, the store is whole again without the one that is lost
    Loop loop(kLoop);
    auto store = open(loop, folder.path());

    KURA_CHECK(store.has_value() && (*store)->stats().unread_records == 0 && (*store)->stats().objects == 6);
    KURA_CHECK(std::filesystem::exists(folder.path() + kFirstLog + std::string(".broken")));
}

KURA_TEST(records_behind_a_broken_one_are_counted_and_kept)
{
    auto fill = [](const std::string &path)
    {
        Loop loop(kLoop);
        auto store = open_store(loop, quick(path));

        KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->create_bucket(loop, "saves", done); }).has_value());

        for (int index = 0; index < 6; index++)
        {
            put(loop, *store, "saves", "k" + std::to_string(index), pattern(300, static_cast<uint64_t>(index)));
        }
    };
    auto compact = [](Loop &loop, Store &store)
    { return wait<kura::CompactResult>(loop, [&](Callback<kura::CompactResult> done) { store.compact(loop, 0.9, done); }); };

    // Half a record at the end is what a crash leaves, nothing is missing
    {
        TempFolder folder;
        Loop loop(kLoop);

        fill(folder.path());

        std::string log = slurp(folder.path() + kFirstLog);

        std::ofstream(folder.path() + kFirstLog, std::ios::binary | std::ios::trunc) << log.substr(0, log.size() - 5) << std::string(3000, '\0');

        auto store = open(loop, folder.path());

        KURA_CHECK(store.has_value() && (*store)->stats().unread_records == 0 && (*store)->stats().objects == 5);
        KURA_CHECK(compact(loop, **store).has_value());
    }

    TempFolder folder;

    fill(folder.path());

    // One byte in the middle: the third object, behind the bucket and two others
    {
        std::string log = slurp(folder.path() + kFirstLog);
        std::size_t position = 0;

        for (int index = 0; index < 3; index++)
        {
            position += 8 + Decoder(std::string_view(log).substr(position, 4)).u32();
        }

        log[position + 30] = static_cast<char>(log[position + 30] ^ 1);
        std::ofstream(folder.path() + kFirstLog, std::ios::binary | std::ios::trunc) << log;
    }

    {
        Loop loop(kLoop);
        auto store = open(loop, folder.path());

        KURA_CHECK(store.has_value() && (*store)->stats().unread_records == 3 && (*store)->stats().objects == 2);
        KURA_CHECK(*read(loop, **store, "saves", "k1") == pattern(300, 1));
        KURA_CHECK(compact(loop, **store).error() == Error::Corrupt);

        // It goes on with what it has, the records stay in a file of their own when a snapshot takes the place of the log
        put(loop, **store, "saves", "later", pattern(300, 9));
        (void)wait<void>(loop, [&](kura::DoneCallback done) { (*store)->snapshot(loop, done); });

        for (int round = 0; round < 2000 && !std::filesystem::exists(folder.path() + kFirstLog + std::string(".broken")); round++)
        {
            tsunagi::Timer pause(loop);
            bool rang = false;

            pause.after(std::chrono::milliseconds(1), [&rang] { rang = true; });

            while (!rang)
            {
                loop.wait();
            }
        }

        KURA_CHECK(std::filesystem::exists(folder.path() + kFirstLog + std::string(".broken")) && !std::filesystem::exists(folder.path() + kFirstLog));
    }

    Loop loop(kLoop);
    auto store = open(loop, folder.path());

    KURA_CHECK(store.has_value() && (*store)->stats().unread_records == 0 && (*store)->stats().objects == 3);
    KURA_CHECK(*read(loop, **store, "saves", "later") == pattern(300, 9) && compact(loop, **store).has_value());
}
