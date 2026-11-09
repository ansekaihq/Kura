#include "support.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

using kagune::Loop;
using kagune::LoopOptions;
using kakuhou::Callback;
using kakuhou::Change;
using kakuhou::ChangeKind;
using kakuhou::CompactResult;
using kakuhou::Error;
using kakuhou::ObjectInfo;
using kakuhou::Options;
using kakuhou::Range;
using kakuhou::Store;
using kakuhou::test::open_store;
using kakuhou::test::pattern;
using kakuhou::test::put;
using kakuhou::test::read;
using kakuhou::test::TempFolder;
using kakuhou::test::wait;

namespace
{
    constexpr LoopOptions kLoop{.entries = 256, .buffer_count = 16, .buffer_size = 2048};

    Options small(const std::string &path)
    {
        return {.path = path, .chunk_size = 64 * 1024, .segment_size = 1024 * 1024};
    }

    void make_bucket(Loop &loop, Store &store, const std::string &name)
    {
        KAKUHOU_CHECK(wait<void>(loop, [&](kakuhou::DoneCallback done) { store.create_bucket(loop, name, done); }).has_value());
    }

    Error error_of(std::expected<void, Error> result)
    {
        KAKUHOU_CHECK(!result.has_value());
        return result.error();
    }
} // namespace

KAKUHOU_TEST(buckets_have_rules)
{
    TempFolder folder;
    Loop loop(kLoop);
    auto store = open_store(loop, small(folder.path()));

    for (const char *bad : {"ab", "Upper", "-start", "end.", "with space", "a_b"})
    {
        KAKUHOU_CHECK(error_of(wait<void>(loop, [&](kakuhou::DoneCallback done) { store->create_bucket(loop, bad, done); })) == Error::InvalidName);
    }

    make_bucket(loop, *store, "saves");
    KAKUHOU_CHECK(error_of(wait<void>(loop, [&](kakuhou::DoneCallback done) { store->create_bucket(loop, "saves", done); })) == Error::BucketExists);
    KAKUHOU_CHECK(store->buckets() == std::vector<std::string>{"saves"});

    put(loop, *store, "saves", "a", "x");
    KAKUHOU_CHECK(error_of(wait<void>(loop, [&](kakuhou::DoneCallback done) { store->drop_bucket(loop, "saves", done); })) == Error::BucketNotEmpty);
    KAKUHOU_CHECK(error_of(wait<void>(loop, [&](kakuhou::DoneCallback done) { store->drop_bucket(loop, "nothing", done); })) == Error::BucketNotFound);
    KAKUHOU_CHECK(!store->put(loop, "nothing", "a").has_value() && store->put(loop, "nothing", "a").error() == Error::BucketNotFound);
    KAKUHOU_CHECK(store->put(loop, "saves", "").error() == Error::InvalidName);
    KAKUHOU_CHECK(store->put(loop, "saves", std::string(1025, 'k')).error() == Error::InvalidName);
}

KAKUHOU_TEST(objects_come_back_whole)
{
    TempFolder folder;
    Loop loop(kLoop);
    auto store = open_store(loop, small(folder.path()));

    make_bucket(loop, *store, "saves");

    ObjectInfo info = put(loop, *store, "saves", "hello.txt", "hello", {"text/plain", {{"owner", "alice"}}});

    KAKUHOU_CHECK(info.size == 5 && info.etag == "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824");
    KAKUHOU_CHECK(info.sequence == 2 && info.created_ms > 0);
    KAKUHOU_CHECK(*read(loop, *store, "saves", "hello.txt") == "hello");

    auto head = store->head("saves", "hello.txt");

    KAKUHOU_CHECK(head->content_type == "text/plain" && head->metadata.at("owner") == "alice" && head->etag == info.etag);
    KAKUHOU_CHECK(store->head("saves", "nope").error() == Error::NotFound);
    KAKUHOU_CHECK(read(loop, *store, "saves", "nope").error() == Error::NotFound);

    // Empty objects are objects too
    KAKUHOU_CHECK(put(loop, *store, "saves", "empty", "").size == 0);
    KAKUHOU_CHECK(*read(loop, *store, "saves", "empty") == "");
}

KAKUHOU_TEST(a_big_object_streams_in_and_out)
{
    TempFolder folder;
    Loop loop(kLoop);
    auto store = open_store(loop, small(folder.path()));
    std::string bytes = pattern(3 * 1024 * 1024 + 12345, 7);

    make_bucket(loop, *store, "replays");

    // Odd pieces cross the chunk borders in every way
    auto writer = store->put(loop, "replays", "match.bin");
    std::size_t offset = 0;
    std::size_t step = 1;

    while (offset < bytes.size())
    {
        std::size_t size = std::min(step, bytes.size() - offset);

        KAKUHOU_CHECK(wait<void>(loop, [&](kakuhou::DoneCallback done) { writer->write(std::string_view(bytes).substr(offset, size), done); }).has_value());
        offset += size;
        step = step * 3 + 17;
    }

    auto info = wait<ObjectInfo>(loop, [&](Callback<ObjectInfo> done) { writer->finish(done); });

    KAKUHOU_CHECK(info.has_value() && info->size == bytes.size());
    KAKUHOU_CHECK(*read(loop, *store, "replays", "match.bin", std::nullopt, 7777) == bytes);

    // Ranges on and around the chunk borders
    for (uint64_t start : std::vector<uint64_t>{0, 1, 65535, 65536, 65537, 1048576, bytes.size() - 1})
    {
        for (uint64_t length : std::vector<uint64_t>{0, 1, 100, 65536, 200000})
        {
            if (start + length > bytes.size())
            {
                continue;
            }

            KAKUHOU_CHECK(*read(loop, *store, "replays", "match.bin", Range{start, length}, 3000) == bytes.substr(start, length));
        }
    }

    KAKUHOU_CHECK(read(loop, *store, "replays", "match.bin", Range{bytes.size(), 1}).error() == Error::InvalidRange);
    KAKUHOU_CHECK(read(loop, *store, "replays", "match.bin", Range{bytes.size() + 1, 0}).error() == Error::InvalidRange);
    KAKUHOU_CHECK(store->stats().segments >= 3);
}

KAKUHOU_TEST(writers_say_no_to_misuse)
{
    TempFolder folder;
    Loop loop(kLoop);
    Options options = small(folder.path());

    options.max_object_size = 100;

    auto store = open_store(loop, options);

    make_bucket(loop, *store, "b-1");

    auto writer = store->put(loop, "b-1", "k");
    std::string big(101, 'x');

    KAKUHOU_CHECK(wait<void>(loop, [&](kakuhou::DoneCallback done) { writer->write(big, done); }).error() == Error::TooLarge);
    KAKUHOU_CHECK(wait<ObjectInfo>(loop, [&](Callback<ObjectInfo> done) { writer->finish(done); }).has_value());
    KAKUHOU_CHECK(wait<ObjectInfo>(loop, [&](Callback<ObjectInfo> done) { writer->finish(done); }).error() == Error::Finished);
    KAKUHOU_CHECK(wait<void>(loop, [&](kakuhou::DoneCallback done) { writer->write(big, done); }).error() == Error::Finished);
}

KAKUHOU_TEST(overwrite_delete_and_list)
{
    TempFolder folder;
    Loop loop(kLoop);
    auto store = open_store(loop, small(folder.path()));

    make_bucket(loop, *store, "saves");

    for (std::string key : {"players/1/a", "players/1/b", "players/2/a", "players/10/a", "public/news", "players/1/c"})
    {
        put(loop, *store, "saves", key, key);
    }

    put(loop, *store, "saves", "players/1/a", "second");
    KAKUHOU_CHECK(*read(loop, *store, "saves", "players/1/a") == "second");

    auto page = store->list("saves", "players/1/");
    std::vector<std::string> keys;

    for (const auto &object : page->objects)
    {
        keys.push_back(object.key);
    }

    KAKUHOU_CHECK((keys == std::vector<std::string>{"players/1/a", "players/1/b", "players/1/c"}) && !page->next);

    auto first = store->list("saves", "players/", "", 2);

    // Keys sort as bytes, the next page starts after the last key of this one
    KAKUHOU_CHECK(first->objects.size() == 2 && first->next == "players/1/b");

    auto second = store->list("saves", "players/", *first->next, 10);

    KAKUHOU_CHECK(second->objects.size() == 3 && second->objects.front().key == "players/1/c" && second->objects.back().key == "players/2/a" && !second->next);
    KAKUHOU_CHECK(store->list("nothing").error() == Error::BucketNotFound);

    KAKUHOU_CHECK(wait<void>(loop, [&](kakuhou::DoneCallback done) { store->remove(loop, "saves", "players/1/b", done); }).has_value());
    KAKUHOU_CHECK(error_of(wait<void>(loop, [&](kakuhou::DoneCallback done) { store->remove(loop, "saves", "players/1/b", done); })) == Error::NotFound);
    KAKUHOU_CHECK(store->list("saves")->objects.size() == 5);
}

KAKUHOU_TEST(a_reader_keeps_its_version)
{
    TempFolder folder;
    Loop loop(kLoop);
    auto store = open_store(loop, small(folder.path()));
    std::string first = pattern(200000, 1);

    make_bucket(loop, *store, "saves");
    put(loop, *store, "saves", "k", first);

    auto reader = store->get(loop, "saves", "k");

    put(loop, *store, "saves", "k", "new");
    KAKUHOU_CHECK(wait<void>(loop, [&](kakuhou::DoneCallback done) { store->remove(loop, "saves", "k", done); }).has_value());

    std::string bytes;
    std::string buffer(50000, '\0');

    while (reader->remaining() > 0)
    {
        auto count = wait<std::size_t>(loop, [&](Callback<std::size_t> done) { reader->read(buffer, done); });
        bytes.append(buffer, 0, *count);
    }

    KAKUHOU_CHECK(bytes == first);
}

KAKUHOU_TEST(uploads_join_parts_without_copies)
{
    TempFolder folder;
    Loop loop(kLoop);
    auto store = open_store(loop, small(folder.path()));
    std::string one = pattern(150000, 1);
    std::string two = pattern(70000, 2);
    std::string three = pattern(5, 3);

    make_bucket(loop, *store, "assets");

    auto upload = wait<std::string>(loop, [&](Callback<std::string> done) { store->begin_upload(loop, "assets", "pack.zip", {"application/zip", {}}, done); });

    KAKUHOU_CHECK(upload.has_value() && upload->size() == 32);

    auto part = [&](uint32_t number, const std::string &bytes, const std::string &id)
    {
        auto writer = store->put_part(loop, id, number);

        KAKUHOU_CHECK(writer.has_value());
        KAKUHOU_CHECK(wait<void>(loop, [&](kakuhou::DoneCallback done) { writer->write(bytes, done); }).has_value());

        return wait<ObjectInfo>(loop, [&](Callback<ObjectInfo> done) { writer->finish(done); });
    };

    // Out of order, and one part is sent again
    KAKUHOU_CHECK(part(3, three, *upload)->size == 5);
    KAKUHOU_CHECK(part(1, "wrong", *upload)->size == 5);
    KAKUHOU_CHECK(part(2, two, *upload).has_value());
    KAKUHOU_CHECK(part(1, one, *upload)->size == one.size());
    KAKUHOU_CHECK(store->put_part(loop, *upload, 0).error() == Error::InvalidPart);
    KAKUHOU_CHECK(store->put_part(loop, "nothing", 1).error() == Error::UploadNotFound);
    KAKUHOU_CHECK(store->head("assets", "pack.zip").error() == Error::NotFound);

    KAKUHOU_CHECK(wait<ObjectInfo>(loop, [&](Callback<ObjectInfo> done) { store->complete_upload(loop, *upload, {1, 4}, done); }).error() == Error::InvalidPart);
    KAKUHOU_CHECK(wait<ObjectInfo>(loop, [&](Callback<ObjectInfo> done) { store->complete_upload(loop, *upload, {1, 1}, done); }).error() == Error::InvalidPart);

    uint64_t disk = store->stats().disk_bytes;
    auto info = wait<ObjectInfo>(loop, [&](Callback<ObjectInfo> done) { store->complete_upload(loop, *upload, {1, 2, 3}, done); });

    KAKUHOU_CHECK(info.has_value() && info->size == one.size() + two.size() + 5 && info->etag.ends_with("-3"));
    KAKUHOU_CHECK(info->content_type == "application/zip");
    KAKUHOU_CHECK(store->stats().disk_bytes == disk);
    KAKUHOU_CHECK(*read(loop, *store, "assets", "pack.zip", std::nullopt, 9999) == one + two + three);
    KAKUHOU_CHECK(*read(loop, *store, "assets", "pack.zip", Range{149990, 20}) == (one + two).substr(149990, 20));
    KAKUHOU_CHECK(wait<ObjectInfo>(loop, [&](Callback<ObjectInfo> done) { store->complete_upload(loop, *upload, {1}, done); }).error() == Error::UploadNotFound);

    auto other = wait<std::string>(loop, [&](Callback<std::string> done) { store->begin_upload(loop, "assets", "other", {}, done); });

    KAKUHOU_CHECK(part(1, one, *other).has_value());
    KAKUHOU_CHECK(wait<void>(loop, [&](kakuhou::DoneCallback done) { store->abort_upload(loop, *other, done); }).has_value());
    KAKUHOU_CHECK(store->stats().uploads == 0);
}

KAKUHOU_TEST(everything_survives_a_restart)
{
    TempFolder folder;
    std::string bytes = pattern(500000, 4);
    std::string upload;
    uint64_t sequence = 0;

    {
        Loop loop(kLoop);
        auto store = open_store(loop, small(folder.path()));

        make_bucket(loop, *store, "saves");
        make_bucket(loop, *store, "gone");
        put(loop, *store, "saves", "a", bytes, {"x/y", {{"k", "v"}}});
        put(loop, *store, "saves", "b", "bee");
        put(loop, *store, "saves", "b", "second bee");
        KAKUHOU_CHECK(wait<void>(loop, [&](kakuhou::DoneCallback done) { store->drop_bucket(loop, "gone", done); }).has_value());

        upload = *wait<std::string>(loop, [&](Callback<std::string> done) { store->begin_upload(loop, "saves", "u", {}, done); });

        auto writer = store->put_part(loop, upload, 1);

        KAKUHOU_CHECK(wait<void>(loop, [&](kakuhou::DoneCallback done) { writer->write("part", done); }).has_value());
        KAKUHOU_CHECK(wait<ObjectInfo>(loop, [&](Callback<ObjectInfo> done) { writer->finish(done); }).has_value());

        sequence = store->stats().sequence;
    }

    for (int round = 0; round < 3; round++)
    {
        Loop loop(kLoop);
        auto store = open_store(loop, small(folder.path()));

        KAKUHOU_CHECK(store->buckets() == std::vector<std::string>{"saves"});
        KAKUHOU_CHECK(*read(loop, *store, "saves", "a") == bytes);
        KAKUHOU_CHECK(*read(loop, *store, "saves", "b") == "second bee");
        KAKUHOU_CHECK(store->head("saves", "a")->metadata.at("k") == "v");
        KAKUHOU_CHECK(store->stats().sequence == sequence + (round == 2 ? 1 : 0));

        if (round == 1)
        {
            // A snapshot replaces the logs, the next start reads it
            KAKUHOU_CHECK(wait<void>(loop, [&](kakuhou::DoneCallback done) { store->snapshot(loop, done); }).has_value());
            KAKUHOU_CHECK(wait<ObjectInfo>(loop, [&](Callback<ObjectInfo> done) { store->complete_upload(loop, upload, {1}, done); }).has_value());
        }

        if (round == 2)
        {
            KAKUHOU_CHECK(*read(loop, *store, "saves", "u") == "part");
        }
    }

    std::size_t logs = 0;

    for (const auto &entry : std::filesystem::directory_iterator(folder.path() + "/log"))
    {
        logs += entry.path().extension() == ".log" ? 1 : 0;
    }

    KAKUHOU_CHECK(logs <= 3);
}

KAKUHOU_TEST(changes_tell_a_replica_what_happened)
{
    TempFolder folder;
    Loop loop(kLoop);
    Options options = small(folder.path());

    options.kept_changes = 4;

    auto store = open_store(loop, options);

    make_bucket(loop, *store, "saves");
    put(loop, *store, "saves", "a", "1");
    put(loop, *store, "saves", "b", "2");
    KAKUHOU_CHECK(wait<void>(loop, [&](kakuhou::DoneCallback done) { store->remove(loop, "saves", "a", done); }).has_value());

    auto all = store->changes(0);

    KAKUHOU_CHECK(all.has_value() && all->size() == 4);
    KAKUHOU_CHECK((*all)[0].kind == ChangeKind::CreateBucket && (*all)[1].key == "a" && (*all)[3].kind == ChangeKind::Delete);
    KAKUHOU_CHECK((*all)[3].sequence == 4);
    KAKUHOU_CHECK(store->changes(2)->size() == 2);
    KAKUHOU_CHECK(store->changes(2, 1)->size() == 1);

    put(loop, *store, "saves", "c", "3");

    // The oldest change fell out, a replica that is that far behind copies everything
    KAKUHOU_CHECK(store->changes(0).error() == Error::TooOld);
    KAKUHOU_CHECK(store->changes(1)->size() == 4);
}

KAKUHOU_TEST(a_flipped_byte_is_found)
{
    TempFolder folder;
    std::string bytes = pattern(100000, 5);

    {
        Loop loop(kLoop);
        auto store = open_store(loop, small(folder.path()));

        make_bucket(loop, *store, "saves");
        put(loop, *store, "saves", "a", bytes);
    }

    // Change one byte in the middle of the data, below every check of the file system
    std::string segment = folder.path() + "/data/00000001.seg";
    int fd = ::open(segment.c_str(), O_RDWR);
    char byte = 0;

    KAKUHOU_CHECK(::pread(fd, &byte, 1, 50000) == 1);
    byte ^= 0x20;
    KAKUHOU_CHECK(::pwrite(fd, &byte, 1, 50000) == 1);
    ::close(fd);

    Loop loop(kLoop);
    auto store = open_store(loop, small(folder.path()));

    KAKUHOU_CHECK(read(loop, *store, "saves", "a").error() == Error::Corrupt);
}

KAKUHOU_TEST(a_torn_log_end_is_skipped)
{
    TempFolder folder;

    {
        Loop loop(kLoop);
        auto store = open_store(loop, small(folder.path()));

        make_bucket(loop, *store, "saves");
        put(loop, *store, "saves", "a", "kept");
    }

    // A crash in the middle of a record leaves half of it
    for (const auto &entry : std::filesystem::directory_iterator(folder.path() + "/log"))
    {
        std::ofstream(entry.path(), std::ios::app) << std::string("\x30\x00\x00\x00garbage of a record that never finished", 44);
    }

    for (int round = 0; round < 2; round++)
    {
        Loop loop(kLoop);
        auto store = open_store(loop, small(folder.path()));

        KAKUHOU_CHECK(*read(loop, *store, "saves", "a") == "kept");
        put(loop, *store, "saves", "b" + std::to_string(round), "after");
    }

    Loop loop(kLoop);
    auto store = open_store(loop, small(folder.path()));

    KAKUHOU_CHECK(*read(loop, *store, "saves", "b0") == "after" && *read(loop, *store, "saves", "b1") == "after");
}

KAKUHOU_TEST(compaction_gives_space_back)
{
    TempFolder folder;
    std::vector<std::string> values;

    {
        Loop loop(kLoop);
        auto store = open_store(loop, small(folder.path()));

        make_bucket(loop, *store, "saves");

        for (int index = 0; index < 60; index++)
        {
            values.push_back(pattern(50000, static_cast<uint64_t>(index)));
            put(loop, *store, "saves", "k" + std::to_string(index), values.back());
        }

        // A reader that is open before the compaction keeps reading after it
        auto reader = store->get(loop, "saves", "k3");

        for (int index = 0; index < 60; index++)
        {
            if (index % 5 != 3)
            {
                KAKUHOU_CHECK(wait<void>(loop, [&](kakuhou::DoneCallback done) { store->remove(loop, "saves", "k" + std::to_string(index), done); }).has_value());
            }
        }

        uint64_t before = store->stats().disk_bytes;
        auto result = wait<CompactResult>(loop, [&](Callback<CompactResult> done) { store->compact(loop, 0.5, done); });

        KAKUHOU_CHECK(result.has_value() && result->segments >= 2 && result->freed_bytes > 0);
        KAKUHOU_CHECK(store->stats().disk_bytes < before);

        std::string bytes;
        std::string buffer(65536, '\0');

        while (reader->remaining() > 0)
        {
            bytes.append(buffer, 0, *wait<std::size_t>(loop, [&](Callback<std::size_t> done) { reader->read(buffer, done); }));
        }

        KAKUHOU_CHECK(bytes == values[3]);

        for (int index = 3; index < 60; index += 5)
        {
            KAKUHOU_CHECK(*read(loop, *store, "saves", "k" + std::to_string(index)) == values[static_cast<std::size_t>(index)]);
        }
    }

    Loop loop(kLoop);
    auto store = open_store(loop, small(folder.path()));

    for (int index = 3; index < 60; index += 5)
    {
        KAKUHOU_CHECK(*read(loop, *store, "saves", "k" + std::to_string(index)) == values[static_cast<std::size_t>(index)]);
    }

    KAKUHOU_CHECK(store->list("saves")->objects.size() == 12);
}

KAKUHOU_TEST(a_dropped_writer_stays_silent)
{
    TempFolder folder;
    Loop loop(kLoop);
    auto store = open_store(loop, small(folder.path()));
    bool called = false;

    make_bucket(loop, *store, "saves");

    {
        auto writer = store->put(loop, "saves", "half");
        std::string bytes = pattern(300000, 6);

        writer->write(bytes, [&](std::expected<void, Error>) { called = true; });
    }

    put(loop, *store, "saves", "other", "fine");

    KAKUHOU_CHECK(!called);
    KAKUHOU_CHECK(store->head("saves", "half").error() == Error::NotFound);
    KAKUHOU_CHECK(*read(loop, *store, "saves", "other") == "fine");
}

KAKUHOU_TEST(many_loops_write_at_once)
{
    TempFolder folder;
    std::shared_ptr<Store> store;

    {
        Loop loop(kLoop);

        store = open_store(loop, small(folder.path()));
        make_bucket(loop, *store, "saves");
    }

    std::vector<std::thread> threads;
    std::atomic<int> written = 0;

    // Each thread has its own loop, the writes share one log and one fsync
    for (int thread = 0; thread < 6; thread++)
    {
        threads.emplace_back([&, thread]
        {
            Loop loop(kLoop);

            for (int index = 0; index < 40; index++)
            {
                std::string key = std::to_string(thread) + "/" + std::to_string(index);

                put(loop, *store, "saves", key, pattern(static_cast<std::size_t>(index * 997 % 90000), static_cast<uint64_t>(thread * 1000 + index)));
                written++;
            }
        });
    }

    for (auto &thread : threads)
    {
        thread.join();
    }

    KAKUHOU_CHECK(written == 240);

    store.reset();

    Loop loop(kLoop);

    store = open_store(loop, small(folder.path()));

    for (int thread = 0; thread < 6; thread++)
    {
        for (int index = 0; index < 40; index++)
        {
            std::string key = std::to_string(thread) + "/" + std::to_string(index);

            KAKUHOU_CHECK(*read(loop, *store, "saves", key) == pattern(static_cast<std::size_t>(index * 997 % 90000), static_cast<uint64_t>(thread * 1000 + index)));
        }
    }

    KAKUHOU_CHECK(store->stats().objects == 240 && store->stats().sequence == 241);
}

KAKUHOU_TEST(a_loop_that_stops_leaves_no_one_waiting)
{
    // A real disk, the fsync has to take long enough for the other loop to stop under it
    TempFolder folder(".");
    std::shared_ptr<Store> store;

    {
        Loop loop(kLoop);

        store = open_store(loop, small(folder.path()));
        make_bucket(loop, *store, "saves");
    }

    // Many writes in the air on two loops, the first loop stops turning as soon as its own are answered
    auto burst = [&store](const std::string &prefix, int count)
    {
        Loop loop(kLoop);
        int started = 0;
        int finished = 0;
        bool done = false;
        std::function<void()> next;

        next = [&]
        {
            if (started == count)
            {
                return;
            }

            store->put_bytes(loop, "saves", prefix + std::to_string(started++), std::string(512, 'x'), {}, [&](std::expected<ObjectInfo, Error> info)
            {
                KAKUHOU_CHECK(info.has_value());

                done = ++finished == count;
                next();
            });
        };

        for (int index = 0; index < 32; index++)
        {
            next();
        }

        kakuhou::test::drive(loop, done);
    };

    for (int round = 0; round < 20; round++)
    {
        std::thread quick([&] { burst("quick/" + std::to_string(round) + "/", 100); });
        std::thread long_one([&] { burst("long/" + std::to_string(round) + "/", 340); });

        quick.join();
        long_one.join();
    }

    KAKUHOU_CHECK(store->stats().objects == 20 * 440);
}

KAKUHOU_TEST(small_objects_survive_a_lost_segment)
{
    TempFolder folder;
    std::shared_ptr<Store> store;

    {
        Loop loop(kLoop);

        store = open_store(loop, small(folder.path()));
        make_bucket(loop, *store, "saves");

        // Small enough to ride in the log, so their answer didn't wait for the segment
        put(loop, *store, "saves", "a", pattern(1000, 1));
        put(loop, *store, "saves", "b", pattern(60000, 2));
        put(loop, *store, "saves", "b", pattern(30000, 3));
        put(loop, *store, "saves", "empty", "");
    }

    store.reset();

    // A power cut can lose every byte that the segments had in the page cache
    for (const auto &entry : std::filesystem::directory_iterator(folder.path() + "/data"))
    {
        std::filesystem::resize_file(entry.path(), 0);
    }

    for (int open = 0; open < 2; open++)
    {
        Loop loop(kLoop);

        store = open_store(loop, small(folder.path()));

        KAKUHOU_CHECK(*read(loop, *store, "saves", "a") == pattern(1000, 1));
        KAKUHOU_CHECK(*read(loop, *store, "saves", "b") == pattern(30000, 3));
        KAKUHOU_CHECK(read(loop, *store, "saves", "empty")->empty());

        store.reset();
    }
}
