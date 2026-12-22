#pragma once

// Persistently mapped per-frame linear ring buffers (vertex streaming, BDA DrawParams, and texture staging).

#include "vk_context.hpp"
#include "vk_resources.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace mhf::psp::vk {

struct MappedRingBuffer {
    Buffer storage;
    VkBuffer buffer = VK_NULL_HANDLE; // borrow of storage.buffer
    VkDeviceAddress device_address = 0;
    std::uint8_t *mapped = nullptr;
    std::size_t capacity = 0;
    std::size_t offset = 0;
    std::size_t peak = 0;
    std::uint32_t failures = 0;

    MappedRingBuffer() = default;
    // Slices and RingRefs point at this object, so it never copies or moves.
    MappedRingBuffer(const MappedRingBuffer &) = delete;
    MappedRingBuffer &operator=(const MappedRingBuffer &) = delete;

    // `name` labels the allocation in VMA statistics (MHF_TRACE=memory).
    bool create(const Context &ctx, const char *name, std::size_t bytes, VkBufferUsageFlags usage);
    void destroy(const Context &ctx);
    // Each reset starts a generation: data allocated before it may already be overwritten.
    std::uint64_t generation = 0;
    // Only once the GPU has finished with the previous generation. Also frees pages idle for kIdleResets resets.
    void reset() noexcept;
    static constexpr unsigned kIdleResets = 256;

    struct Slice {
        std::uint8_t *ptr = nullptr;
        VkBuffer buffer = VK_NULL_HANDLE; // offset is into this buffer: the base ring or an overflow page
        std::size_t offset = 0;
        VkDeviceAddress address = 0;
    };
    [[nodiscard]] Slice allocate(std::size_t bytes, std::size_t alignment = 16);
    [[nodiscard]] std::size_t used() const noexcept { return offset + extra_used_; }
    [[nodiscard]] std::size_t total_capacity() const noexcept;
    // Includes unused storage for stale-address diagnostics.
    [[nodiscard]] bool owns(VkDeviceAddress address) const noexcept;
    // Whether the range belongs to this frame's current generation, including overflow pages.
    [[nodiscard]] bool holds(VkDeviceAddress address, std::size_t bytes) const noexcept;

private:
    struct Page {
        Buffer storage;
        std::size_t used = 0;
        unsigned idle = 0;
    };
    const Context *context_ = nullptr;
    VkBufferUsageFlags usage_ = 0;
    std::vector<Page> pages_;
    std::size_t extra_used_ = 0;
    [[nodiscard]] Slice allocate_page(std::size_t bytes, std::size_t alignment);
};

// An allocation kept across draws. It stays usable only while the ring that is being recorded is the one it
// came from, in the same generation: a mid-frame submit moves recording to another frame slot's rings.
struct RingRef {
    const MappedRingBuffer *ring = nullptr;
    std::uint64_t generation = 0;
    VkDeviceAddress address = 0;
    [[nodiscard]] VkDeviceAddress in(const MappedRingBuffer &current) const noexcept {
        return ring == &current && generation == current.generation ? address : 0u;
    }
};

} // namespace mhf::psp::vk
