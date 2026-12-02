#include "support.hpp"

#include <sys/resource.h>

#include <csignal>
#include <filesystem>

using tsunagi::Loop;
using tsunagi::LoopOptions;
using kura::Error;
using kura::Options;
using kura::test::open_store;
using kura::test::put;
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
