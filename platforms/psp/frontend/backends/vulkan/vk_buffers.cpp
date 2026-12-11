#include "vk_buffers.hpp"

#include <cstdio>

namespace mhf::psp::vk {

bool MappedRingBuffer::create(const Context &ctx, const char *name, std::size_t bytes, VkBufferUsageFlags usage) {
    if (!storage.empty()) destroy(ctx);
    if (!storage.create(ctx, name, bytes, usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, upload_memory())) {
        std::fprintf(stderr, "[vk] ring buffer '%s' (%zu bytes) creation failed\n", name ? name : "", bytes);
        return false;
    }
    buffer = storage.buffer;
    mapped = static_cast<std::uint8_t *>(storage.mapped);
    device_address = storage.address;
    capacity = bytes;
    offset = 0;
    if (mapped == nullptr || device_address == 0) {
        destroy(ctx);
        return false;
    }
    return true;
}

void MappedRingBuffer::destroy(const Context &ctx) {
    storage.destroy_now(ctx);
    buffer = VK_NULL_HANDLE;
    mapped = nullptr;
    device_address = 0;
    capacity = 0;
    offset = 0;
}

MappedRingBuffer::Slice MappedRingBuffer::allocate(std::size_t bytes, std::size_t alignment) {
    const std::size_t aligned = (offset + alignment - 1u) & ~(alignment - 1u);
    if (aligned > capacity || bytes > capacity - aligned) {
        ++failures;
        return {};
    }
    offset = aligned + bytes;
    if (offset > peak) peak = offset;
    return {mapped + aligned, aligned, device_address + aligned};
}

} // namespace mhf::psp::vk
