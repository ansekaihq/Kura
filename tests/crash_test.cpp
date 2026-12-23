#include "support.hpp"

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <thread>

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
} // namespace

KURA_TEST(acknowledged_writes_survive_kill_9)
{
    TempFolder folder;
    std::map<std::string, uint64_t> expected; // Key to version, zero means deleted or never written
    uint64_t next_version = 1;
    uint64_t answers = 0;
    std::mt19937 random(42);

    for (int round = 0; round < 25; round++)
    {
        int pipe_fds[2];

        KURA_CHECK(::pipe(pipe_fds) == 0);

        pid_t pid = ::fork();

        if (pid == 0)
        {
            ::close(pipe_fds[0]);
            child(folder.path(), pipe_fds[1], next_version, static_cast<unsigned>(round));
        }

        ::close(pipe_fds[1]);

        // Let it run for a while, sometimes it dies very early
        ::usleep(static_cast<useconds_t>(random() % 400000 + 20000));
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);

        std::string lines;
        char buffer[4096];
        ssize_t count = 0;

        while ((count = ::read(pipe_fds[0], buffer, sizeof(buffer))) > 0)
        {
            lines.append(buffer, static_cast<std::size_t>(count));
        }

        ::close(pipe_fds[0]);

        // A half line never counts
        std::istringstream stream(lines.substr(0, lines.rfind('\n') + 1));
        std::string kind;
        std::string key;
        uint64_t version = 0;
        std::optional<std::pair<std::string, uint64_t>> unsure; // The one call that started and got no answer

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

        Loop loop({.entries = 256});
        auto store = open_store(loop, options(folder.path()));

        if (unsure && !expected.contains(unsure->first))
        {
            expected[unsure->first] = 0;
        }

        // Every key is in its acknowledged state, or in the state of the call that didn't answer
        for (auto &[name, wanted] : expected)
        {
            auto bytes = read(loop, *store, "crash", name);
            auto holds = [&](uint64_t state) { return state == 0 ? !bytes && bytes.error() == Error::NotFound : bytes && *bytes == pattern(size_of(state), state); };
            bool open_call = unsure && unsure->first == name;

            if (!holds(wanted) && !(open_call && holds(unsure->second)))
            {
                std::fprintf(stderr, "round %d key %s wanted %llu or %lld: %s\n", round, name.c_str(), static_cast<unsigned long long>(wanted),
                             open_call ? static_cast<long long>(unsure->second) : -1LL, bytes ? "other bytes" : kura::describe(bytes.error()));
                KURA_CHECK(false);
            }

            // The next round starts from what is on the disk
            if (open_call && holds(unsure->second))
            {
                wanted = unsure->second;
            }
        }

        // Every object in the store is readable and whole
        for (const auto &object : store->list("crash", "", "", 100000)->objects)
        {
            auto bytes = read(loop, *store, "crash", object.key);

            KURA_CHECK(bytes.has_value() && bytes->size() == object.size);
        }

        std::fprintf(stderr, "round %d: %zu keys checked, %llu answers so far\n", round, expected.size(), static_cast<unsigned long long>(answers));
    }

    KURA_CHECK(answers > 100);
}

KURA_TEST(calls_in_the_air_survive_kill_9_during_snapshots)
{
    TempFolder folder;
    kura::test::LaneBook book;
    std::mt19937 random(43);

    for (int round = 0; round < 30; round++)
    {
        int pipe_fds[2];

        KURA_CHECK(::pipe(pipe_fds) == 0);

        // Some of them sync, the others are so quick that every kill comes in the middle of a snapshot
        Options quick = options(folder.path());

        quick.sync = round % 2 == 0;

        pid_t pid = ::fork();

        if (pid == 0)
        {
            ::close(pipe_fds[0]);
            kura::test::run_lanes(quick, pipe_fds[1], book.next_version(), static_cast<unsigned>(round));
        }

        ::close(pipe_fds[1]);

        // The pipe is small, somebody has to read while the lanes run
        std::thread reader([&] { book.read(pipe_fds[0]); });

        ::usleep(static_cast<useconds_t>(random() % 400000 + 30000));
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);
        reader.join();
        ::close(pipe_fds[0]);

        Loop loop({.entries = 256});
        auto store = open_store(loop, options(folder.path()));

        book.check(loop, *store);
        std::fprintf(stderr, "round %d: %llu answers so far\n", round, static_cast<unsigned long long>(book.answers()));
    }

    KURA_CHECK(book.answers() > 1000);
}
