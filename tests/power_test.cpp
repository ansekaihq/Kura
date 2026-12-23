#include "support.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <spawn.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <functional>
#include <thread>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <sstream>

using tsunagi::Loop;
using kura::Callback;
using kura::CompactResult;
using kura::Error;
using kura::Options;
using kura::Store;
using kura::test::open_store;
using kura::test::pattern;
using kura::test::read;
using kura::test::TempFolder;
using kura::test::wait;

namespace
{
    Options options(const std::string &path)
    {
        return {.path = path, .chunk_size = 32 * 1024, .segment_size = 512 * 1024, .snapshot_after = 64 * 1024};
    }

    std::size_t size_of(uint64_t version)
    {
        return static_cast<std::size_t>(version * 7919 % 150000);
    }

    // Run a program and wait for it, the result is its exit code
    int run(std::vector<std::string> arguments)
    {
        std::vector<char *> pointers;

        for (auto &argument : arguments)
        {
            pointers.push_back(argument.data());
        }

        pointers.push_back(nullptr);

        pid_t pid = 0;
        int status = 0;

        // A busy mount is tried again, its complaints would only fill the output
        posix_spawn_file_actions_t actions;

        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

        int spawned = posix_spawnp(&pid, pointers[0], &actions, nullptr, pointers.data(), environ);

        posix_spawn_file_actions_destroy(&actions);

        if (spawned != 0)
        {
            return -1;
        }

        ::waitpid(pid, &status, 0);

        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }

    // The file system that plays the page cache runs in the front, the power cut is its unmount
    pid_t mount(const std::string &state, const std::string &point, unsigned seed)
    {
        std::vector<std::string> arguments = {KURA_POWERCUT_FS, state, std::to_string(seed), point, "-f", "-s"};
        std::vector<char *> pointers;

        for (auto &argument : arguments)
        {
            pointers.push_back(argument.data());
        }

        pointers.push_back(nullptr);

        pid_t pid = 0;

        KURA_CHECK(posix_spawn(&pid, KURA_POWERCUT_FS, nullptr, nullptr, pointers.data(), environ) == 0);

        // The mount is ready when the folder belongs to another file system
        for (int tries = 0; tries < 200; tries++)
        {
            if (run({"mountpoint", "-q", point}) == 0)
            {
                return pid;
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        KURA_CHECK(false);
        return pid;
    }

    void cut_power(pid_t daemon, const std::string &point)
    {
        // The killed process can hold the mount for a moment while the kernel closes its ring
        for (int tries = 0; tries < 200 && run({"fusermount3", "-u", point}) != 0; tries++)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        int status = 0;

        ::waitpid(daemon, &status, 0);
    }

    // Writes, deletes, compacts and snapshots until it is killed, it sends every call before it starts and again when the store answers
    [[noreturn]] void child(const std::string &path, int out, uint64_t first_version, unsigned seed)
    {
        Loop loop({.entries = 256});
        auto store = open_store(loop, options(path));
        std::mt19937 random(seed);
        uint64_t version = first_version;

        if (store->buckets().empty())
        {
            (void)wait<void>(loop, [&](kura::DoneCallback done) { store->create_bucket(loop, "crash", done); });
        }

        while (true)
        {
            int action = static_cast<int>(random() % 20);
            std::string key = "k" + std::to_string(random() % 40);

            if (action < 15)
            {
                // The intent comes first, the store can finish the write and die before the answer is sent
                dprintf(out, "I %s %llu\n", key.c_str(), static_cast<unsigned long long>(version));

                auto info = wait<kura::ObjectInfo>(loop, [&](Callback<kura::ObjectInfo> done) { store->put_bytes(loop, "crash", key, pattern(size_of(version), version), {}, done); });

                if (info)
                {
                    dprintf(out, "P %s %llu\n", key.c_str(), static_cast<unsigned long long>(version));
                }

                version++;
            }
            else if (action < 18)
            {
                dprintf(out, "I %s 0\n", key.c_str());

                if (wait<void>(loop, [&](kura::DoneCallback done) { store->remove(loop, "crash", key, done); }))
                {
                    dprintf(out, "D %s 0\n", key.c_str());
                }
            }
            else if (action == 18)
            {
                (void)wait<CompactResult>(loop, [&](Callback<CompactResult> done) { store->compact(loop, 0.6, done); });
            }
            else
            {
                (void)wait<void>(loop, [&](kura::DoneCallback done) { store->snapshot(loop, done); });
            }
        }
    }

    // Keeps many puts in the air at once, every answer is written down; after a failure a lane stops, the store is broken then
    [[noreturn]] void flood(const std::string &path, int out, uint64_t first_version)
    {
        Loop loop({.entries = 256});
        auto store = open_store(loop, options(path));
        uint64_t version = first_version;

        if (store->buckets().empty())
        {
            (void)wait<void>(loop, [&](kura::DoneCallback done) { store->create_bucket(loop, "crash", done); });
        }

        std::function<void()> issue = [&]
        {
            uint64_t mine = version++;
            std::string key = "c" + std::to_string(mine);

            store->put_bytes(loop, "crash", key, pattern(size_of(mine), mine), {}, [&, mine, key](std::expected<kura::ObjectInfo, Error> info)
            {
                dprintf(out, "%c %s %llu\n", info ? 'P' : 'F', key.c_str(), static_cast<unsigned long long>(mine));

                if (info)
                {
                    issue();
                }
            });
        };

        for (int lane = 0; lane < 16; lane++)
        {
            issue();
        }

        bool never = false;

        kura::test::drive(loop, never);
        std::_Exit(0);
    }
} // namespace

KURA_TEST(a_failed_fsync_breaks_no_promise)
{
    TempFolder folder;
    std::string state = folder.path() + "/disk";
    std::string point = folder.path() + "/mount";
    std::map<std::string, uint64_t> kept; // Every put that was answered as kept
    uint64_t next_version = 1;
    int failed_rounds = 0;
    std::mt19937 random(11);

    std::filesystem::create_directories(state);
    std::filesystem::create_directories(point);

    for (int round = 0; round < 12; round++)
    {
        // Some fsync of this round fails, the writes in the air around it are the ones that could be promised wrongly
        ::setenv("POWERCUT_FAIL_SYNC", std::to_string(random() % 60 + 4).c_str(), 1);

        pid_t daemon = mount(state, point, static_cast<unsigned>(round * 17 + 3));

        ::unsetenv("POWERCUT_FAIL_SYNC");

        int pipe_fds[2];

        KURA_CHECK(::pipe(pipe_fds) == 0);

        pid_t pid = ::fork();

        if (pid == 0)
        {
            ::close(pipe_fds[0]);
            flood(point + "/store", pipe_fds[1], next_version);
        }

        ::close(pipe_fds[1]);
        ::usleep(static_cast<useconds_t>(random() % 700000 + 800000));
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);
        cut_power(daemon, point);

        std::string lines;
        char buffer[4096];
        ssize_t count = 0;

        while ((count = ::read(pipe_fds[0], buffer, sizeof(buffer))) > 0)
        {
            lines.append(buffer, static_cast<std::size_t>(count));
        }

        ::close(pipe_fds[0]);

        std::istringstream stream(lines.substr(0, lines.rfind('\n') + 1));
        std::string kind;
        std::string key;
        uint64_t version = 0;
        bool failed = false;

        while (stream >> kind >> key >> version)
        {
            next_version = std::max(next_version, version + 1000);
            failed = failed || kind == "F";

            if (kind == "P")
            {
                kept[key] = version;
            }
        }

        failed_rounds += failed ? 1 : 0;

        if (!std::filesystem::exists(state + "/store"))
        {
            KURA_CHECK(kept.empty());
            continue;
        }

        // The disk alone after the cut: every put that was answered as kept is there, whole
        Loop loop({.entries = 256});
        auto store = open_store(loop, options(state + "/store"));

        for (const auto &[name, wanted] : kept)
        {
            auto bytes = read(loop, *store, "crash", name);

            if (!bytes || *bytes != pattern(size_of(wanted), wanted))
            {
                std::fprintf(stderr, "round %d: %s was answered as kept and is %s\n", round, name.c_str(), bytes ? "other bytes" : kura::describe(bytes.error()));
                KURA_CHECK(false);
            }
        }

        std::fprintf(stderr, "round %d: %zu kept puts checked, a failed fsync in %d rounds so far\n", round, kept.size(), failed_rounds);
    }

    KURA_CHECK(failed_rounds > 0);
}

KURA_TEST(acknowledged_writes_survive_a_power_cut)
{
    TempFolder folder;
    std::string state = folder.path() + "/disk";
    std::string point = folder.path() + "/mount";
    std::map<std::string, uint64_t> expected; // Key to version, zero means deleted or never written
    uint64_t next_version = 1;
    uint64_t answers = 0;
    std::mt19937 random(7);

    std::filesystem::create_directories(state);
    std::filesystem::create_directories(point);

    for (int round = 0; round < 20; round++)
    {
        pid_t daemon = mount(state, point, static_cast<unsigned>(round * 31 + 5));
        int pipe_fds[2];

        KURA_CHECK(::pipe(pipe_fds) == 0);

        pid_t pid = ::fork();

        if (pid == 0)
        {
            ::close(pipe_fds[0]);
            child(point + "/store", pipe_fds[1], next_version, static_cast<unsigned>(round));
        }

        ::close(pipe_fds[1]);

        ::usleep(static_cast<useconds_t>(random() % 1500000 + 300000));
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);

        // Everything that only lived in the page cache is gone now, apart from a random part of it
        cut_power(daemon, point);

        std::string lines;
        char buffer[4096];
        ssize_t count = 0;

        while ((count = ::read(pipe_fds[0], buffer, sizeof(buffer))) > 0)
        {
            lines.append(buffer, static_cast<std::size_t>(count));
        }

        ::close(pipe_fds[0]);

        std::istringstream stream(lines.substr(0, lines.rfind('\n') + 1));
        std::string kind;
        std::string key;
        uint64_t version = 0;
        std::optional<std::pair<std::string, uint64_t>> unsure;

        while (stream >> kind >> key >> version)
        {
            if (kind == "I")
            {
                unsure = {key, version};
                next_version = std::max(next_version, version + 1);
                continue;
            }

            expected[key] = kind == "P" ? version : 0;
            unsure.reset();
            answers++;
        }

        // A store that never got its bucket on the disk has nothing to check yet
        if (!std::filesystem::exists(state + "/store"))
        {
            KURA_CHECK(answers == 0);
            continue;
        }

        Loop loop({.entries = 256});
        auto store = open_store(loop, options(state + "/store"));

        if (unsure && !expected.contains(unsure->first))
        {
            expected[unsure->first] = 0;
        }

        for (auto &[name, wanted] : expected)
        {
            auto bytes = read(loop, *store, "crash", name);
            auto holds = [&](uint64_t value) { return value == 0 ? !bytes && (bytes.error() == Error::NotFound || bytes.error() == Error::BucketNotFound) : bytes && *bytes == pattern(size_of(value), value); };
            bool open_call = unsure && unsure->first == name;

            if (!holds(wanted) && !(open_call && holds(unsure->second)))
            {
                std::fprintf(stderr, "round %d key %s wanted %llu or %lld: %s\n", round, name.c_str(), static_cast<unsigned long long>(wanted),
                             open_call ? static_cast<long long>(unsure->second) : -1LL, bytes ? "other bytes" : kura::describe(bytes.error()));
                KURA_CHECK(false);
            }

            if (open_call && holds(unsure->second))
            {
                wanted = unsure->second;
            }
        }

        // Every object the store lists is readable and whole
        if (auto page = store->list("crash", "", "", 100000))
        {
            for (const auto &object : page->objects)
            {
                auto bytes = read(loop, *store, "crash", object.key);

                KURA_CHECK(bytes.has_value() && bytes->size() == object.size);
            }
        }

        std::fprintf(stderr, "round %d: %zu keys checked, %llu answers so far\n", round, expected.size(), static_cast<unsigned long long>(answers));
    }

    KURA_CHECK(answers > 50);
}

KURA_TEST(calls_in_the_air_survive_a_power_cut_during_snapshots)
{
    TempFolder folder;
    std::string state = folder.path() + "/disk";
    std::string point = folder.path() + "/mount";
    kura::test::LaneBook book;
    std::mt19937 random(13);

    std::filesystem::create_directories(state);
    std::filesystem::create_directories(point);

    for (int round = 0; round < 20; round++)
    {
        pid_t daemon = mount(state, point, static_cast<unsigned>(round * 13 + 1));
        int pipe_fds[2];

        KURA_CHECK(::pipe(pipe_fds) == 0);

        pid_t pid = ::fork();

        if (pid == 0)
        {
            ::close(pipe_fds[0]);
            kura::test::run_lanes(options(point + "/store"), pipe_fds[1], book.next_version(), static_cast<unsigned>(round));
        }

        ::close(pipe_fds[1]);

        std::thread reader([&] { book.read(pipe_fds[0]); });

        ::usleep(static_cast<useconds_t>(random() % 1500000 + 300000));
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);
        reader.join();
        ::close(pipe_fds[0]);
        cut_power(daemon, point);

        if (!std::filesystem::exists(state + "/store"))
        {
            KURA_CHECK(book.answers() == 0);
            continue;
        }

        Loop loop({.entries = 256});
        auto store = open_store(loop, options(state + "/store"));

        book.check(loop, *store);
        std::fprintf(stderr, "round %d: %llu answers so far\n", round, static_cast<unsigned long long>(book.answers()));
    }

    KURA_CHECK(book.answers() > 300);
}
