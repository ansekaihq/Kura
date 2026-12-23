#pragma once

#include "kura/kura.hpp"

#include "tsunagi/core/loop.hpp"
#include "tsunagi/core/timer.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <string>

// Stop the test binary if the condition is false, it also works in release builds
#define KURA_CHECK(condition)                                                                \
    do                                                                                          \
    {                                                                                           \
        if (!(condition))                                                                       \
        {                                                                                       \
            std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); \
            std::abort();                                                                       \
        }                                                                                       \
    } while (false)

// Define a test, it runs from main of support.cpp
#define KURA_TEST(name)                                               \
    static void name();                                                  \
    static kura::test::Registration name##_registration(#name, name); \
    static void name()

namespace kura::test
{
    using TestFunction = void (*)();

    class Registration
    {
    public:
        Registration(const char *name, TestFunction function);
    };

    // A folder that is removed at the end of the test
    class TempFolder
    {
    public:
        // In /tmp unless a base is given, /tmp is often memory where fsync costs nothing
        explicit TempFolder(const std::string &base = "/tmp");
        ~TempFolder();

        const std::string &path() const;

    private:
        std::string path_;
    };

    // Turn the loop until the flag is set, another loop can be the one that sets it
    void drive(tsunagi::Loop &loop, const bool &done);

    // Run a call that answers through a callback and wait for the answer
    template <typename Value>
    std::expected<Value, Error> wait(tsunagi::Loop &loop, std::function<void(Callback<Value>)> call)
    {
        std::optional<std::expected<Value, Error>> result;
        bool done = false;

        call([&](std::expected<Value, Error> answer)
        {
            result.emplace(std::move(answer));
            done = true;
        });

        drive(loop, done);

        return std::move(*result);
    }

    // Open a store in a folder
    std::shared_ptr<Store> open_store(tsunagi::Loop &loop, Options options);

    // Write an object and wait
    ObjectInfo put(tsunagi::Loop &loop, Store &store, const std::string &bucket, const std::string &key, const std::string &bytes, PutOptions options = {});

    // Write a part of an upload and wait
    std::expected<ObjectInfo, Error> put_part(tsunagi::Loop &loop, Store &store, const std::string &upload, uint32_t number, const std::string &bytes);

    // Read an object, or a part of it, in pieces of a size
    std::expected<std::string, Error> read(tsunagi::Loop &loop, Store &store, const std::string &bucket, const std::string &key, std::optional<Range> range = std::nullopt, std::size_t piece = 4096);

    // Bytes that are different for every seed
    std::string pattern(std::size_t size, uint64_t seed);

    // Many calls in the air at once until the process is killed: every lane writes, deletes and uploads in parts under keys of its own,
    // and snapshots and compactions run between them all the time. What it starts and what was answered goes to out
    [[noreturn]] void run_lanes(const Options &options, int out, uint64_t first_version, unsigned seed);

    // What the lanes were told, kept over all the kills
    class LaneBook
    {
    public:
        // Take in what a killed process wrote before it died
        void read(int in);

        // Every key holds what was answered last, or what a call that got no answer would leave
        void check(tsunagi::Loop &loop, Store &store);

        uint64_t next_version() const;
        uint64_t answers() const;

    private:
        std::map<std::string, uint64_t> kept_;   // Key to version, zero means deleted
        std::map<std::string, uint64_t> unsure_; // The call of a lane that started and got no answer
        uint64_t next_version_ = 1;
        uint64_t answers_ = 0;
    };
} // namespace kura::test
