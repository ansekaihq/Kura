#include "support.hpp"

#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <utility>
#include <vector>

namespace
{
    std::vector<std::pair<const char *, kakuhou::test::TestFunction>> &tests()
    {
        static std::vector<std::pair<const char *, kakuhou::test::TestFunction>> list;

        return list;
    }
} // namespace

kakuhou::test::Registration::Registration(const char *name, TestFunction function)
{
    tests().emplace_back(name, function);
}

kakuhou::test::TempFolder::TempFolder(const std::string &base)
{
    std::string pattern = base + "/kakuhou_XXXXXX";
    KAKUHOU_CHECK(::mkdtemp(pattern.data()) != nullptr);
    path_ = pattern;
}

kakuhou::test::TempFolder::~TempFolder()
{
    std::filesystem::remove_all(path_);
}

const std::string &kakuhou::test::TempFolder::path() const
{
    return path_;
}

void kakuhou::test::drive(kagune::Loop &loop, const bool &done)
{
    // A post from another loop doesn't keep a loop alive, the timer does
    kagune::Timer keep(loop);

    keep.every(std::chrono::milliseconds(1), [] {});

    while (!done)
    {
        loop.wait();
    }
}

std::shared_ptr<kakuhou::Store> kakuhou::test::open_store(kagune::Loop &loop, Options options)
{
    auto store = wait<std::shared_ptr<Store>>(loop, [&](Callback<std::shared_ptr<Store>> done) { Store::open(loop, options, done); });

    KAKUHOU_CHECK(store.has_value());

    return *store;
}

kakuhou::ObjectInfo kakuhou::test::put(kagune::Loop &loop, Store &store, const std::string &bucket, const std::string &key, const std::string &bytes, PutOptions options)
{
    auto info = wait<ObjectInfo>(loop, [&](Callback<ObjectInfo> done) { store.put_bytes(loop, bucket, key, bytes, options, done); });

    KAKUHOU_CHECK(info.has_value());

    return *info;
}

std::expected<std::string, kakuhou::Error> kakuhou::test::read(kagune::Loop &loop, Store &store, const std::string &bucket, const std::string &key, std::optional<Range> range, std::size_t piece)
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

std::string kakuhou::test::pattern(std::size_t size, uint64_t seed)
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

int main()
{
    // A hang under a debugger stops here, so the stacks show where it waits
    if (const char *seconds = std::getenv("KAKUHOU_WATCHDOG"))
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
