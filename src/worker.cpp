#include "worker.hpp"

#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <optional>

/**
 * Usings
 */
using kura::detail::Worker;

Worker::Worker()
{
    std::mutex ready_mutex;
    std::condition_variable ready;
    std::exception_ptr failure;

    // The notify stays under the lock, the constructor and its locals can't be gone before it
    auto tell = [&](tsunagi::Loop *loop, tsunagi::Timer *keep, std::exception_ptr problem)
    {
        std::scoped_lock lock(ready_mutex);

        loop_ = loop;
        keep_ = keep;
        failure = problem;
        ready.notify_one();
    };

    thread_ = std::thread([&tell]
    {
        std::optional<tsunagi::Loop> loop;

        try
        {
            loop.emplace(tsunagi::LoopOptions{.entries = 64});
        }
        catch (...)
        {
            tell(nullptr, nullptr, std::current_exception());
            return;
        }

        // A post doesn't keep run() going, the timer does
        tsunagi::Timer keep(*loop);

        keep.every(std::chrono::hours(1), [] {});
        tell(&*loop, &keep, nullptr);
        loop->run();
    });

    std::unique_lock lock(ready_mutex);

    ready.wait(lock, [&] { return loop_ != nullptr || failure != nullptr; });

    if (failure)
    {
        lock.unlock();
        thread_.join();
        std::rethrow_exception(failure);
    }
}

/**
 * Destructor
 */
Worker::~Worker()
{
    // Without the timer the loop turns until the kernel gave everything back
    loop_->post([keep = keep_] { keep->stop(); });

    if (thread_.get_id() == std::this_thread::get_id())
    {
        thread_.detach();
        return;
    }

    thread_.join();
}

/**
 * Get the loop
 */
tsunagi::Loop &Worker::loop() const
{
    return *loop_;
}
