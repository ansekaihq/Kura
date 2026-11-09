#pragma once

#include "kakuhou/kakuhou.hpp"

#include "kagune/core/loop.hpp"
#include "kagune/core/timer.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <functional>
#include <optional>
#include <string>

// Stop the test binary if the condition is false, it also works in release builds
#define KAKUHOU_CHECK(condition)                                                                \
    do                                                                                          \
    {                                                                                           \
        if (!(condition))                                                                       \
        {                                                                                       \
            std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); \
            std::abort();                                                                       \
        }                                                                                       \
    } while (false)

// Define a test, it runs from main of support.cpp
#define KAKUHOU_TEST(name)                                               \
    static void name();                                                  \
    static kakuhou::test::Registration name##_registration(#name, name); \
    static void name()

namespace kakuhou::test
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
    void drive(kagune::Loop &loop, const bool &done);

    // Run a call that answers through a callback and wait for the answer
    template <typename Value>
    std::expected<Value, Error> wait(kagune::Loop &loop, std::function<void(Callback<Value>)> call)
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
    std::shared_ptr<Store> open_store(kagune::Loop &loop, Options options);

    // Write an object and wait
    ObjectInfo put(kagune::Loop &loop, Store &store, const std::string &bucket, const std::string &key, const std::string &bytes, PutOptions options = {});

    // Read an object, or a part of it, in pieces of a size
    std::expected<std::string, Error> read(kagune::Loop &loop, Store &store, const std::string &bucket, const std::string &key, std::optional<Range> range = std::nullopt, std::size_t piece = 4096);

    // Bytes that are different for every seed
    std::string pattern(std::size_t size, uint64_t seed);
} // namespace kakuhou::test
