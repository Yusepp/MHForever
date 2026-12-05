#pragma once

// Minimal cooperative fibers on minicoro coroutines (an assembly context switch on Linux and Windows x86-64).
// Every PSP thread runs on one fiber; the scheduler resumes it on the host thread and it suspends back to it.

#include <cstddef>

struct mco_coro;

namespace mhf::psp {

class Fiber {
public:
    using Entry = void (*)(void *argument);

    Fiber(std::size_t stack_size, Entry entry, void *argument);
    ~Fiber();
    Fiber(const Fiber &) = delete;
    Fiber &operator=(const Fiber &) = delete;

    // Runs this fiber until it suspends. Called by the scheduler, never from inside a fiber.
    void resume();
    // Returns from the running fiber to the scheduler that resumed it.
    static void suspend();

private:
    static void start(mco_coro *coroutine);
    mco_coro *coroutine_{};
    Entry entry_;
    void *argument_;
};

} // namespace mhf::psp
