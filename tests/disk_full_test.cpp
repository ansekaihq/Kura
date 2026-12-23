#include "engine.hpp"
#include "support.hpp"

#include <sys/resource.h>

#include <csignal>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <thread>

using tsunagi::Loop;
using tsunagi::LoopOptions;
using kura::Callback;
using kura::CompactResult;
using kura::Error;
using kura::ObjectInfo;
using kura::Options;
using kura::test::open_store;
using kura::test::pattern;
using kura::test::put;
using kura::test::read;
using kura::test::TempFolder;
using kura::test::wait;

namespace
{
    constexpr LoopOptions kLoop{.entries = 256, .buffer_count = 16, .buffer_size = 2048};

    Options small(const std::string &path)
    {
        return {.path = path, .chunk_size = 64 * 1024, .segment_size = 1024 * 1024};
    }

    // The biggest a file of this process may grow, like a disk that has no more room; a write past it fails instead of the signal
    void limit_files(rlim_t bytes)
    {
        rlimit limit{};

        KURA_CHECK(getrlimit(RLIMIT_FSIZE, &limit) == 0);
        limit.rlim_cur = bytes;
        KURA_CHECK(setrlimit(RLIMIT_FSIZE, &limit) == 0);
    }

    uintmax_t log_size(const std::string &folder)
    {
        uintmax_t size = 0;

        for (const auto &entry : std::filesystem::directory_iterator(folder + "/log"))
        {
            size = std::max(size, entry.file_size());
        }

        return size;
    }

    // Read every file of a store, what a crash at this moment leaves behind
    // It stays in memory, a copy on the disk would need the room that isn't there
    std::map<std::string, std::string> image_of(const std::string &folder)
    {
        std::map<std::string, std::string> files;

        for (const auto &entry : std::filesystem::recursive_directory_iterator(folder))
        {
            if (entry.is_regular_file())
            {
                std::ifstream file(entry.path(), std::ios::binary);

                files[std::filesystem::relative(entry.path(), folder)] = std::string(std::istreambuf_iterator<char>(file), {});
            }
        }

        return files;
    }

    void write_image(const std::map<std::string, std::string> &files, const std::string &folder)
    {
        for (const auto &[name, bytes] : files)
        {
            std::filesystem::path path = std::filesystem::path(folder) / name;

            std::filesystem::create_directories(path.parent_path());
            std::ofstream(path, std::ios::binary) << bytes;
        }
    }
} // namespace

KURA_TEST(a_full_disk_holds_changes_until_it_has_room)
{
    TempFolder folder;
    Loop loop(kLoop);
    auto store = open_store(loop, small(folder.path()));

    KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->create_bucket(loop, "saves", done); }).has_value());
    put(loop, *store, "saves", "kept", "a save that stays");
    put(loop, *store, "saves", "gone", "a save that goes");

    std::signal(SIGXFSZ, SIG_IGN);
    limit_files(log_size(folder.path()));

    // The record of the delete can't reach the log, it waits and is written once there is room
    std::optional<std::expected<void, Error>> removed;
    std::optional<std::expected<void, Error>> refused;
    bool done = false;
    auto started = std::chrono::steady_clock::now();

    store->remove(loop, "saves", "gone", [&](std::expected<void, Error> result)
    {
        removed = result;
        done = true;
    });

    tsunagi::Timer meanwhile(loop);
    tsunagi::Timer room(loop);

    // Nothing new is taken while a record waits, the store answers at once
    meanwhile.after(std::chrono::milliseconds(500), [&]
    {
        KURA_CHECK(!removed.has_value());
        store->remove(loop, "saves", "kept", [&](std::expected<void, Error> result) { refused = result; });
    });

    room.after(std::chrono::milliseconds(1500), [] { limit_files(RLIM_INFINITY); });

    kura::test::drive(loop, done);

    KURA_CHECK(removed.has_value() && removed->has_value());
    KURA_CHECK(std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(1500));
    KURA_CHECK(refused.has_value() && !refused->has_value() && refused->error() == Error::Io);

    // The store goes on as if nothing happened
    KURA_CHECK(!store->head("saves", "gone").has_value() && store->head("saves", "gone").error() == Error::NotFound);
    KURA_CHECK(store->head("saves", "kept").has_value());
    put(loop, *store, "saves", "after", "a save after the full disk");

    // And a restart reads the whole log, the delete and what came after it
    store.reset();
    store = open_store(loop, small(folder.path()));

    KURA_CHECK(!store->head("saves", "gone").has_value());
    KURA_CHECK(store->head("saves", "kept").has_value());
    KURA_CHECK(store->head("saves", "after").has_value());
}

KURA_TEST(a_disk_that_stays_full_breaks_nothing)
{
    TempFolder folder;
    Loop loop(kLoop);
    auto store = open_store(loop, small(folder.path()));

    KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->create_bucket(loop, "saves", done); }).has_value());
    put(loop, *store, "saves", "gone", "a save that goes");

    std::signal(SIGXFSZ, SIG_IGN);
    limit_files(log_size(folder.path()));
    kura::detail::log_tries = 2;

    // Nobody waits for ever, the caller hears that there is no room
    auto removed = wait<void>(loop, [&](kura::DoneCallback done) { store->remove(loop, "saves", "gone", done); });

    KURA_CHECK(!removed.has_value() && removed.error() == Error::NoSpace);
    KURA_CHECK(!wait<void>(loop, [&](kura::DoneCallback done) { store->create_bucket(loop, "other", done); }).has_value());

    // A snapshot would need the record too, it gives up with the others and leaves nothing behind
    KURA_CHECK(!wait<void>(loop, [&](kura::DoneCallback done) { store->snapshot(loop, done); }).has_value());

    limit_files(RLIM_INFINITY);

    // The same store takes changes again as soon as the record found its room, nobody has to start it again
    for (int waited = 0; !wait<void>(loop, [&](kura::DoneCallback done) { store->create_bucket(loop, "other", done); }).has_value(); waited++)
    {
        KURA_CHECK(waited < 500);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    kura::detail::log_tries = 60;
    put(loop, *store, "saves", "after", "a save after the full disk");
    KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->snapshot(loop, done); }).has_value());
    KURA_CHECK(!std::filesystem::exists(folder.path() + "/snapshot.tmp"));

    store.reset();
    store = open_store(loop, small(folder.path()));

    KURA_CHECK(!store->head("saves", "gone").has_value() && store->head("saves", "after").has_value() && store->buckets().size() == 2);
}

KURA_TEST(a_store_that_is_dropped_on_a_full_disk_writes_nothing_later)
{
    TempFolder folder;
    Loop loop(kLoop);
    auto store = open_store(loop, small(folder.path()));

    KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->create_bucket(loop, "saves", done); }).has_value());
    put(loop, *store, "saves", "a", "first");
    put(loop, *store, "saves", "b", "second");

    std::signal(SIGXFSZ, SIG_IGN);

    uintmax_t size = log_size(folder.path());
    std::optional<std::expected<void, Error>> removed;
    bool done = false;

    limit_files(size);
    store->remove(loop, "saves", "a", [&](std::expected<void, Error> result)
    {
        removed = result;
        done = true;
    });

    // The first try failed for sure, the next one is on its way when the store goes
    tsunagi::Timer later(loop);
    bool waited = false;

    later.after(std::chrono::milliseconds(1000), [&] { waited = true; });
    kura::test::drive(loop, waited);
    KURA_CHECK(!done);
    store.reset();
    limit_files(RLIM_INFINITY);

    // Its caller hears of it, and another store works in the folder at once
    kura::test::drive(loop, done);
    KURA_CHECK(!removed->has_value());
    store = open_store(loop, small(folder.path()));

    auto kept = store->head("saves", "a").has_value();

    put(loop, *store, "saves", "c", "third");
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    store.reset();
    store = open_store(loop, small(folder.path()));

    KURA_CHECK(store->head("saves", "a").has_value() == kept && *read(loop, *store, "saves", "b") == "second" && *read(loop, *store, "saves", "c") == "third");
}

KURA_TEST(new_objects_leave_room_for_the_rest)
{
    TempFolder folder;
    Loop loop(kLoop);
    Options options = small(folder.path());

    options.keep_free = 1024 * 1024;

    auto store = open_store(loop, options);
    auto put_error = [&](std::size_t size)
    {
        auto info = wait<ObjectInfo>(loop, [&](Callback<ObjectInfo> done) { store->put_bytes(loop, "saves", "new", std::string(size, 'x'), {}, done); });

        return info ? std::optional<Error>() : info.error();
    };

    KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->create_bucket(loop, "saves", done); }).has_value());
    put(loop, *store, "saves", "old", pattern(200000, 1));
    put(loop, *store, "saves", "older", pattern(200000, 2));

    // Less than what new objects have to leave
    kura::detail::room_of_disk = 1000 * 1024;
    KURA_CHECK(put_error(100) == Error::NoSpace);
    KURA_CHECK(put_error(300000) == Error::NoSpace);
    KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->snapshot(loop, done); }).error() == Error::NoSpace);

    // An object without bytes costs a record too
    kura::detail::room_of_disk = 500 * 1024;
    KURA_CHECK(put_error(0) == Error::NoSpace);
    KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->create_bucket(loop, "more", done); }).error() == Error::NoSpace);

    // Reads and deletes never stop, that is how room comes back
    kura::detail::room_of_disk = 0;
    KURA_CHECK(*read(loop, *store, "saves", "old") == pattern(200000, 1));
    KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->remove(loop, "saves", "old", done); }).has_value());

    kura::detail::room_of_disk = 2 * 1024 * 1024;
    KURA_CHECK(!put_error(100).has_value() && !put_error(0).has_value());
    KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->snapshot(loop, done); }).has_value());
    kura::detail::room_of_disk = -1;
}

KURA_TEST(compaction_works_with_the_room_there_is)
{
    TempFolder folder;
    Loop loop(kLoop);
    Options options = small(folder.path());

    options.keep_free = 0;
    options.chunk_size = 256 * 1024; // Every object is one chunk

    auto store = open_store(loop, options);
    auto compact = [&] { return wait<CompactResult>(loop, [&](Callback<CompactResult> done) { store->compact(loop, 0.9, done); }); };

    KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->create_bucket(loop, "saves", done); }).has_value());

    // Three segments with 5 objects each: the first loses all of them, the second three and the third two
    for (int index = 0; index < 15; index++)
    {
        put(loop, *store, "saves", std::to_string(index), pattern(200000, static_cast<uint64_t>(index)));
    }

    put(loop, *store, "saves", "last", pattern(100000, 99));
    KURA_CHECK(store->stats().segments == 4);

    for (int index : {0, 1, 2, 3, 4, 5, 6, 7, 10, 11})
    {
        KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->remove(loop, "saves", std::to_string(index), done); }).has_value());
    }

    // Without any room only the segment that needs no copies goes, after that the call says why nothing happens
    kura::detail::room_of_disk = 0;
    KURA_CHECK(compact()->segments == 1);
    KURA_CHECK(compact().error() == Error::NoSpace);

    // Room for the copies of two objects but not of three
    kura::detail::room_of_disk = 500000;
    KURA_CHECK(compact()->segments == 1);
    KURA_CHECK(compact().error() == Error::NoSpace);

    kura::detail::room_of_disk = -1;
    KURA_CHECK(compact()->segments == 1);

    for (int index : {8, 9, 12, 13, 14})
    {
        KURA_CHECK(*read(loop, *store, "saves", std::to_string(index)) == pattern(200000, static_cast<uint64_t>(index)));
    }
}

KURA_TEST(a_segment_stays_until_the_log_let_go_of_it)
{
    TempFolder folder;
    Loop loop(kLoop);
    std::string segment = folder.path() + "/data/00000001.seg";

    {
        auto store = open_store(loop, small(folder.path()));

        KURA_CHECK(wait<void>(loop, [&](kura::DoneCallback done) { store->create_bucket(loop, "saves", done); }).has_value());
        put(loop, *store, "saves", "a", pattern(200000, 1));
    }

    auto store = open_store(loop, small(folder.path()));

    std::signal(SIGXFSZ, SIG_IGN);
    limit_files(0);

    std::optional<std::expected<void, Error>> removed;
    std::optional<std::expected<CompactResult, Error>> compacted;
    std::map<std::string, std::string> left;
    bool done = false;

    // The delete waits for room in the log, a crash now brings the object back and its bytes have to be there
    // Both calls wait for the same fsync after that, and their answers come in any order
    store->remove(loop, "saves", "a", [&](std::expected<void, Error> result)
    {
        removed = result;
        done = compacted.has_value();
    });
    store->compact(loop, 0.5, [&](std::expected<CompactResult, Error> result)
    {
        left = image_of(folder.path());
        compacted = result;
        done = removed.has_value();
    });

    tsunagi::Timer later(loop);

    later.after(std::chrono::milliseconds(400), [&]
    {
        bool waits = !removed && !compacted && std::filesystem::exists(segment);

        // The limit is for the output of a failed check too
        limit_files(RLIM_INFINITY);
        KURA_CHECK(waits);
    });

    kura::test::drive(loop, done);
    KURA_CHECK(removed->has_value() && compacted->has_value() && (*compacted)->segments == 1 && !std::filesystem::exists(segment));

    // A crash right after the segment went finds the delete in the log, the object doesn't come back without its bytes
    TempFolder crashed;

    write_image(left, crashed.path());
    store = open_store(loop, small(crashed.path()));

    auto gone = store->head("saves", "a");

    KURA_CHECK(!gone.has_value() && gone.error() == Error::NotFound);
}
