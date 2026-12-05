#include "fiber.hpp"

#define MINICORO_IMPL
#include <minicoro.h>

#include <cstdlib>
#include <stdexcept>

namespace mhf::psp {

void Fiber::start(mco_coro *coroutine) {
    const auto *fiber = static_cast<const Fiber *>(mco_get_user_data(coroutine));
    fiber->entry_(fiber->argument_);
    std::abort(); // a fiber entry must never return
}

Fiber::Fiber(std::size_t stack_size, Entry entry, void *argument) : entry_(entry), argument_(argument) {
    mco_desc desc = mco_desc_init(&Fiber::start, stack_size); // calloc'd: the OS commits stack pages on first use
    desc.user_data = this;
    if (mco_create(&coroutine_, &desc) != MCO_SUCCESS) {
        throw std::runtime_error("cannot create a fiber");
    }
}

Fiber::~Fiber() { mco_destroy(coroutine_); }

void Fiber::resume() {
    if (mco_resume(coroutine_) != MCO_SUCCESS) std::abort();
}

void Fiber::suspend() {
    if (mco_yield(mco_running()) != MCO_SUCCESS) std::abort();
}

} // namespace mhf::psp
