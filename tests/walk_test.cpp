#include "engine.hpp"
#include "support.hpp"

#include <atomic>
#include <filesystem>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <thread>
#include <vector>

using tsunagi::Loop;
using tsunagi::LoopOptions;
using kura::Callback;
using kura::Change;
using kura::CompactResult;
using kura::Error;
using kura::ObjectInfo;
using kura::Options;
using kura::Store;
using kura::test::open_store;
using kura::test::pattern;
using kura::test::put;
using kura::test::read;
using kura::test::TempFolder;
using kura::test::wait;

namespace
{
    constexpr LoopOptions kLoop{.entries = 256, .buffer_count = 16, .buffer_size = 2048};

    Options quick(const std::string &path)
    {
        return {.path = path, .chunk_size = 64 * 1024, .segment_size = 1024 * 1024, .sync = false};
    }

    void done(std::expected<void, Error> result)
    {
        KURA_CHECK(result.has_value());
    }

    // Runs a function in the middle of every walk over the objects, at places where the lock of the store is free
    class BetweenSteps
    {
    public:
        explicit BetweenSteps(std::function<void()> function)
        {
            kura::detail::before_step = [function, running = false]() mutable
            {
                // What it does can walk too
                if (!running)
                {
                    running = true;
                    function();
                    running = false;
                }
            };
        }

        ~BetweenSteps()
        {
            kura::detail::before_step = nullptr;
        }
    };

    // Changes a store at random and remembers what it must hold
    class Model
    {
    public:
        explicit Model(unsigned seed) : random_(seed)
        {
        }

        void change(Loop &loop, Store &store)
        {
            std::string bucket = "bucket-" + std::to_string(random_() % 3);
            std::string key = "k" + std::to_string(random_() % 900);
            std::string name = bucket + "/" + key;
            auto action = random_() % 100;

            if (!buckets_.contains(bucket))
            {
                done(wait<void>(loop, [&](kura::DoneCallback answer) { store.create_bucket(loop, bucket, answer); }));
                buckets_.insert(bucket);
            }

            if (action < 55)
            {
                objects_[name] = bytes();
                put(loop, store, bucket, key, objects_[name]);
            }
            else if (action < 80)
            {
                auto removed = wait<void>(loop, [&](kura::DoneCallback answer) { store.remove(loop, bucket, key, answer); });

                KURA_CHECK(removed.has_value() == (objects_.erase(name) == 1));
            }
            else if (action < 85)
            {
                begin(loop, store, bucket, key);
            }
            else if (action < 93)
            {
                add_part(loop, store);
            }
            else if (action < 97)
            {
                complete(loop, store);
            }
            else if (action == 97)
            {
                drop_bucket(loop, store, bucket);
            }
            else
            {
                (void)wait<CompactResult>(loop, [&](Callback<CompactResult> answer) { store.compact(loop, 0.9, answer); });
            }
        }

        // Fill two segments and delete half of what is in them, a compaction finds work there
        void leave_garbage(Loop &loop, Store &store)
        {
            std::string bucket = "bucket-0";

            if (buckets_.insert(bucket).second)
            {
                done(wait<void>(loop, [&](kura::DoneCallback answer) { store.create_bucket(loop, bucket, answer); }));
            }

            for (int index = 0; index < 40; index++)
            {
                std::string key = "big" + std::to_string(index);

                objects_[bucket + "/" + key] = pattern(60000, random_());
                put(loop, store, bucket, key, objects_[bucket + "/" + key]);
            }

            for (int index = 0; index < 40; index += 2)
            {
                std::string key = "big" + std::to_string(index);

                objects_.erase(bucket + "/" + key);
                done(wait<void>(loop, [&](kura::DoneCallback answer) { store.remove(loop, bucket, key, answer); }));
            }
        }

        // Compare a store with everything it must hold, and nothing else
        void check(Loop &loop, Store &store)
        {
            uint64_t bytes = 0;
            std::size_t count = 0;

            KURA_CHECK(store.buckets() == std::vector<std::string>(buckets_.begin(), buckets_.end()));

            for (const std::string &bucket : buckets_)
            {
                auto page = store.list(bucket);

                KURA_CHECK(page.has_value() && !page->next);

                for (const ObjectInfo &object : page->objects)
                {
                    auto wanted = objects_.find(bucket + "/" + object.key);
                    auto held = read(loop, store, bucket, object.key);

                    KURA_CHECK(wanted != objects_.end() && held.has_value() && *held == wanted->second);
                    bytes += object.size;
                    count++;
                }
            }

            KURA_CHECK(count == objects_.size() && store.stats().objects == count && store.stats().bytes == bytes);
            KURA_CHECK(store.stats().uploads == uploads_.size());

            for (const auto &[id, upload] : uploads_)
            {
                auto info = store.find_upload(id);

                KURA_CHECK(info.has_value() && info->bucket + "/" + info->key == upload.name && info->parts == upload.parts.size());
            }
        }

    private:
        struct Upload
        {
            std::string name;
            std::map<uint32_t, std::string> parts;
        };

        std::string bytes()
        {
            // Some ride in the log, some have a chunk of their own and a few have more of them
            auto kind = random_() % 20;
            std::size_t size = kind < 14 ? random_() % 300 : kind < 19 ? random_() % 5000 : 60000 + random_() % 90000;

            return pattern(size, random_());
        }

        void begin(Loop &loop, Store &store, const std::string &bucket, const std::string &key)
        {
            auto id = wait<std::string>(loop, [&](Callback<std::string> answer) { store.begin_upload(loop, bucket, key, {}, answer); });

            KURA_CHECK(id.has_value());
            uploads_[*id].name = bucket + "/" + key;
        }

        void add_part(Loop &loop, Store &store)
        {
            if (uploads_.empty())
            {
                return;
            }

            auto upload = std::next(uploads_.begin(), static_cast<std::ptrdiff_t>(random_() % uploads_.size()));
            uint32_t number = static_cast<uint32_t>(random_() % 3 + 1);
            std::string data = bytes();

            KURA_CHECK(kura::test::put_part(loop, store, upload->first, number, data).has_value());
            upload->second.parts[number] = data;
        }

        void complete(Loop &loop, Store &store)
        {
            for (auto &[id, upload] : uploads_)
            {
                if (upload.parts.empty())
                {
                    continue;
                }

                std::vector<uint32_t> numbers;
                std::string whole;

                for (const auto &[number, data] : upload.parts)
                {
                    numbers.push_back(number);
                    whole += data;
                }

                KURA_CHECK(wait<ObjectInfo>(loop, [&](Callback<ObjectInfo> answer) { store.complete_upload(loop, id, numbers, answer); }).has_value());
                objects_[upload.name] = whole;
                uploads_.erase(id);
                return;
            }
        }

        // Empty a bucket and drop it, the next change makes it again under the same name
        void drop_bucket(Loop &loop, Store &store, const std::string &bucket)
        {
            for (auto object = objects_.lower_bound(bucket + "/"); object != objects_.end() && object->first.starts_with(bucket + "/");)
            {
                done(wait<void>(loop, [&](kura::DoneCallback answer) { store.remove(loop, bucket, object->first.substr(bucket.size() + 1), answer); }));
                object = objects_.erase(object);
            }

            done(wait<void>(loop, [&](kura::DoneCallback answer) { store.drop_bucket(loop, bucket, answer); }));
            std::erase_if(uploads_, [&](const auto &upload) { return upload.second.name.starts_with(bucket + "/"); });
            buckets_.erase(bucket);
        }

        std::mt19937 random_;
        std::set<std::string> buckets_;
        std::map<std::string, std::string> objects_;
        std::map<std::string, Upload> uploads_;
    };

    bool same(const Change &left, const Change &right)
    {
        return left.sequence == right.sequence && left.kind == right.kind && left.bucket == right.bucket && left.key == right.key;
    }
} // namespace

KURA_TEST(a_snapshot_misses_no_change_that_comes_meanwhile)
{
    for (unsigned seed = 1; seed <= 12; seed++)
    {
        TempFolder folder;
        TempFolder copies;
        Loop loop(kLoop);
        Model model(seed);
        auto store = open_store(loop, quick(folder.path()));
        int steps = 0;
        std::vector<Model> crashed; // What a crash in the middle has to bring back

        for (int index = 0; index < 1500; index++)
        {
            model.change(loop, *store);
        }

        uint64_t before = store->stats().sequence;

        {
            // The walk has several steps, the store changes a lot before each of them
            BetweenSteps meanwhile([&]
            {
                Loop inner(kLoop);

                for (int index = 0; index < 60; index++)
                {
                    model.change(inner, *store);
                }

                // A copy of the folder is what a killed process leaves
                std::filesystem::copy(folder.path(), copies.path() + "/" + std::to_string(steps++), std::filesystem::copy_options::recursive);
                crashed.push_back(model);
            });

            done(wait<void>(loop, [&](kura::DoneCallback answer) { store->snapshot(loop, answer); }));
        }

        KURA_CHECK(steps >= 3);

        for (int index = 0; index < 50; index++)
        {
            model.change(loop, *store);
        }

        model.check(loop, *store);

        auto changes = *store->changes(before, 100000);

        store.reset();

        // What the snapshot holds and the log behind it make the same store, with the same history for a replica
        store = open_store(loop, quick(folder.path()));
        model.check(loop, *store);
        KURA_CHECK(std::filesystem::exists(folder.path() + "/snapshot") && std::ranges::equal(changes, *store->changes(before, 100000), same));

        for (std::size_t copy = 0; copy < crashed.size(); copy++)
        {
            auto opened = open_store(loop, quick(copies.path() + "/" + std::to_string(copy)));

            crashed[copy].check(loop, *opened);
        }
    }
}

KURA_TEST(compaction_moves_nothing_that_changed_meanwhile)
{
    int steps = 0;

    for (unsigned seed = 1; seed <= 8; seed++)
    {
        TempFolder folder;
        Loop loop(kLoop);
        Model model(seed + 100);
        auto store = open_store(loop, quick(folder.path()));

        for (int index = 0; index < 1500; index++)
        {
            model.change(loop, *store);
        }

        model.leave_garbage(loop, *store);

        {
            BetweenSteps meanwhile([&]
            {
                Loop inner(kLoop);

                steps++;

                for (int index = 0; index < 60; index++)
                {
                    model.change(inner, *store);
                }
            });

            KURA_CHECK(wait<CompactResult>(loop, [&](Callback<CompactResult> answer) { store->compact(loop, 0.95, answer); }).has_value());
        }

        model.check(loop, *store);
        store.reset();
        store = open_store(loop, quick(folder.path()));
        model.check(loop, *store);
    }

    KURA_CHECK(steps >= 16);
}

KURA_TEST(other_threads_read_and_write_between_two_steps)
{
    TempFolder folder;
    Loop loop(kLoop);
    auto store = open_store(loop, quick(folder.path()));
    int answered = 0;

    done(wait<void>(loop, [&](kura::DoneCallback answer) { store->create_bucket(loop, "saves", answer); }));

    for (int index = 0; index < 1000; index++)
    {
        put(loop, *store, "saves", std::to_string(index), "x");
    }

    // The walk waits for another thread here, it could never answer if the walk kept the lock
    BetweenSteps meanwhile([&]
    {
        std::thread([&]
        {
            Loop inner(kLoop);

            put(inner, *store, "saves", "new", "y");
            KURA_CHECK(*read(inner, *store, "saves", "new") == "y");
            answered++;
        }).join();
    });

    done(wait<void>(loop, [&](kura::DoneCallback answer) { store->snapshot(loop, answer); }));
    KURA_CHECK(answered >= 4);
}

KURA_TEST(a_dropped_store_leaves_its_folder_alone)
{
    TempFolder folder;
    Loop loop(kLoop);
    std::mt19937 random(5);
    Options options = quick(folder.path());
    std::map<std::string, std::string> expected;

    // Every few writes start a snapshot, the store goes away in the middle of one and the next opens the folder at once
    options.snapshot_after = 8 * 1024;

    for (int round = 0; round < 60; round++)
    {
        options.sync = round % 4 == 0;

        auto store = open_store(loop, options);

        if (round == 0)
        {
            done(wait<void>(loop, [&](kura::DoneCallback answer) { store->create_bucket(loop, "saves", answer); }));
        }

        for (const auto &[key, bytes] : expected)
        {
            KURA_CHECK(*read(loop, *store, "saves", key) == bytes);
        }

        for (int index = 0; index < static_cast<int>(random() % 80); index++)
        {
            std::string key = std::to_string(random() % 300);

            expected[key] = pattern(random() % 400, random());
            put(loop, *store, "saves", key, expected[key]);
        }

        if (round % 3 == 0)
        {
            bool called = false;

            store->snapshot(loop, [&](std::expected<void, Error>) { called = true; });
            store.reset();

            // Its answer was on the way already or it never comes
            for (int turn = 0; turn < 3; turn++)
            {
                loop.next_tick([] {});
                loop.wait();
            }

            (void)called;
        }
    }
}

KURA_TEST(writers_can_finish_after_their_store)
{
    TempFolder folder;
    Loop loop(kLoop);
    Options options = quick(folder.path());

    options.sync = true;
    options.snapshot_after = 1;

    auto store = open_store(loop, options);

    done(wait<void>(loop, [&](kura::DoneCallback answer) { store->create_bucket(loop, "saves", answer); }));

    auto writer = store->put(loop, "saves", "late");

    done(wait<void>(loop, [&](kura::DoneCallback answer) { writer->write("still here", answer); }));
    store.reset();
    KURA_CHECK(wait<ObjectInfo>(loop, [&](Callback<ObjectInfo> answer) { writer->finish(answer); }).has_value());
    writer = std::unexpected(Error::Finished);

    store = open_store(loop, options);
    KURA_CHECK(*read(loop, *store, "saves", "late") == "still here");
}

KURA_TEST(short_runs_get_a_snapshot_too)
{
    TempFolder folder;
    Loop loop(kLoop);
    Options options = quick(folder.path());

    options.snapshot_after = 100 * 1024;

    // No run writes enough for a snapshot, together they do
    for (int round = 0; round < 40; round++)
    {
        auto store = open_store(loop, options);

        if (round == 0)
        {
            done(wait<void>(loop, [&](kura::DoneCallback answer) { store->create_bucket(loop, "saves", answer); }));
        }

        for (int index = 0; index < 50; index++)
        {
            put(loop, *store, "saves", std::to_string(index), "x");
        }

        // The snapshot runs on a thread of the store
        for (int waited = 0; round == 39 && !std::filesystem::exists(folder.path() + "/snapshot"); waited++)
        {
            KURA_CHECK(waited < 500);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    auto store = open_store(loop, options);

    KURA_CHECK(store->stats().objects == 50);
}
