#pragma once

#include "tsunagi/core/loop.hpp"
#include "tsunagi/core/timer.hpp"

#include <thread>

namespace kura::detail
{
    // A loop on a thread of its own, for work that can't depend on the loop of a caller
    class Worker
    {
    public:
        // Throws std::system_error if the loop can't be made
        Worker();

        // Destructor, waits until the kernel has nothing of the loop anymore, functions that were posted and didn't run yet are dropped
        // The last owner can be a function on the loop itself, a thread can't wait for itself and ends on its own then
        ~Worker();

        Worker(const Worker &) = delete;
        Worker &operator=(const Worker &) = delete;

        // Get the loop, other threads may only post to it
        tsunagi::Loop &loop() const;

    private:
        tsunagi::Loop *loop_ = nullptr;
        tsunagi::Timer *keep_ = nullptr; // Keeps the loop turning while it has nothing to do
        std::thread thread_;
    };
} // namespace kura::detail
