// Measures what one store does on the disk under it, every write is acknowledged only after fsync
// Usage: store_bench <empty folder on the disk to measure> [threads]

#include "kakuhou/kakuhou.hpp"

#include "kagune/core/loop.hpp"
#include "kagune/core/timer.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;

namespace
{
    constexpr int kSmallPerThread = 20000;
    constexpr std::size_t kSmallSize = 4096;
    constexpr int kSmallInFlight = 64;
    constexpr int kLargePerThread = 32;
    constexpr std::size_t kLargeSize = 8 * 1024 * 1024;
    constexpr int kLargeInFlight = 4;
    constexpr std::size_t kReadPiece = 1024 * 1024;

    // Turn a loop until the work is done, a post from another loop needs the timer to keep it awake
    void drive(kagune::Loop &loop, const bool &done)
    {
        kagune::Timer keep(loop);

        keep.every(std::chrono::milliseconds(1), [] {});

        while (!done)
        {
            loop.wait();
        }
    }

    // Keep a number of puts in the air until all of them are acknowledged
    void put_many(kagune::Loop &loop, kakuhou::Store &store, const std::string &prefix, int count, std::size_t size, int in_flight)
    {
        auto bytes = std::make_shared<std::string>(size, 'k');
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

            std::string key = prefix + std::to_string(started++);

            store.put_bytes(loop, "bench", key, *bytes, {}, [&](std::expected<kakuhou::ObjectInfo, kakuhou::Error> info)
            {
                if (!info)
                {
                    std::fprintf(stderr, "put failed: %s\n", kakuhou::describe(info.error()));
                    std::exit(1);
                }

                done = ++finished == count;

                next();
            });
        };

        for (int index = 0; index < in_flight; index++)
        {
            next();
        }

        drive(loop, done);
    }

    // Read objects one after another in pieces
    uint64_t read_many(kagune::Loop &loop, kakuhou::Store &store, const std::string &prefix, int count)
    {
        std::string buffer(kReadPiece, '\0');
        uint64_t total = 0;

        for (int index = 0; index < count; index++)
        {
            auto reader = store.get(loop, "bench", prefix + std::to_string(index));

            if (!reader)
            {
                std::fprintf(stderr, "get failed: %s\n", kakuhou::describe(reader.error()));
                std::exit(1);
            }

            while (reader->remaining() > 0)
            {
                bool done = false;

                reader->read(std::span<char>(buffer.data(), buffer.size()), [&](std::expected<std::size_t, kakuhou::Error> read)
                {
                    if (!read)
                    {
                        std::fprintf(stderr, "read failed: %s\n", kakuhou::describe(read.error()));
                        std::exit(1);
                    }

                    total += *read;
                    done = true;
                });

                drive(loop, done);
            }
        }

        return total;
    }

    // Run the same step on every thread with its own loop, the result is the seconds of the slowest
    double on_threads(int threads, const std::function<void(kagune::Loop &, int)> &step)
    {
        std::vector<std::jthread> workers;
        Clock::time_point start = Clock::now();

        for (int thread = 0; thread < threads; thread++)
        {
            workers.emplace_back([&step, thread]
            {
                kagune::Loop loop({.entries = 256});

                step(loop, thread);
            });
        }

        workers.clear();

        return std::chrono::duration<double>(Clock::now() - start).count();
    }
} // namespace

int main(int argc, char **argv)
{
    if (argc < 2)
    {
        std::fprintf(stderr, "usage: %s <empty folder> [threads]\n", argv[0]);
        return 1;
    }

    int threads = argc > 2 ? std::atoi(argv[2]) : 4;
    std::shared_ptr<kakuhou::Store> store;

    {
        kagune::Loop loop({.entries = 64});
        bool done = false;

        // BENCH_NOSYNC shows the ceiling of everything that isn't the disk
        kakuhou::Store::open(loop, {.path = argv[1], .sync = std::getenv("BENCH_NOSYNC") == nullptr}, [&](std::expected<std::shared_ptr<kakuhou::Store>, kakuhou::Error> opened)
        {
            if (!opened)
            {
                std::fprintf(stderr, "open failed: %s\n", kakuhou::describe(opened.error()));
                std::exit(1);
            }

            store = *opened;
            opened.value()->create_bucket(loop, "bench", [&](std::expected<void, kakuhou::Error>) { done = true; });
        });

        drive(loop, done);
    }

    double small = on_threads(threads, [&](kagune::Loop &loop, int thread)
    {
        put_many(loop, *store, "small/" + std::to_string(thread) + "/", kSmallPerThread, kSmallSize, kSmallInFlight);
    });

    double large = on_threads(threads, [&](kagune::Loop &loop, int thread)
    {
        put_many(loop, *store, "large/" + std::to_string(thread) + "/", kLargePerThread, kLargeSize, kLargeInFlight);
    });

    std::atomic<uint64_t> read_bytes = 0;

    double read = on_threads(threads, [&](kagune::Loop &loop, int thread)
    {
        read_bytes += read_many(loop, *store, "large/" + std::to_string(thread) + "/", kLargePerThread);
    });

    double small_count = static_cast<double>(threads) * kSmallPerThread;
    double large_bytes = static_cast<double>(threads) * kLargePerThread * kLargeSize;

    std::printf("threads              %d\n", threads);
    std::printf("small writes         %.0f a second (%zu bytes, fsync before every answer)\n", small_count / small, kSmallSize);
    std::printf("large writes         %.0f MB a second (%zu MiB objects)\n", large_bytes / large / 1e6, kLargeSize >> 20);
    std::printf("reads                %.0f MB a second (checksum of every chunk, %.0f MB read)\n", static_cast<double>(read_bytes) / read / 1e6, static_cast<double>(read_bytes) / 1e6);

    return 0;
}
