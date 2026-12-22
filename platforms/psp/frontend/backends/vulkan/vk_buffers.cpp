#include "vk_buffers.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <limits>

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
    params_context_ = usage == VK_BUFFER_USAGE_STORAGE_BUFFER_BIT ? &ctx : nullptr;
    capacity = bytes;
    offset = 0;
    if (mapped == nullptr || device_address == 0) {
        destroy(ctx);
        return false;
    }
    return true;
}

void MappedRingBuffer::destroy(const Context &ctx) {
    for (auto &page : pages_) page.storage.destroy_now(ctx);
    pages_.clear();
    params_context_ = nullptr;
    reset();
    peak = failures = 0;
    storage.destroy_now(ctx);
    buffer = VK_NULL_HANDLE;
    mapped = nullptr;
    device_address = 0;
    capacity = 0;
}

MappedRingBuffer::Slice MappedRingBuffer::allocate(std::size_t bytes, std::size_t alignment) {
    if (alignment == 0 || (alignment & (alignment - 1)) != 0 ||
        used() > std::numeric_limits<std::size_t>::max() - (alignment - 1) ||
        bytes > std::numeric_limits<std::size_t>::max() - (alignment - 1) - used()) {
        ++failures;
        return {};
    }
    const std::size_t aligned = (offset + alignment - 1u) & ~(alignment - 1u);
    if (aligned > capacity || bytes > capacity - aligned) {
        if (params_context_) return allocate_page(bytes, alignment);
        ++failures;
        return {};
    }
    offset = aligned + bytes;
    peak = std::max(peak, used());
    return {mapped + aligned, aligned, device_address + aligned};
}

MappedRingBuffer::Slice MappedRingBuffer::allocate_page(std::size_t bytes, std::size_t alignment) {
    // Keep earlier addresses live, even when one palette array exceeds the entire base ring.
    // These pages share the frame slot's completion wait, reset and shutdown.
    for (auto &page : pages_) {
        const auto start = (page.used + alignment - 1u) & ~(alignment - 1u);
        if (start > page.storage.size || bytes > page.storage.size - start) continue;
        extra_used_ += start + bytes - page.used;
        page.used = start + bytes;
        peak = std::max(peak, used());
        return {static_cast<std::uint8_t *>(page.storage.mapped) + start, start, page.storage.address + start};
    }

    constexpr std::size_t min_page = 1024u * 1024u;
    // Round up so a gradually increasing palette count can reuse its previous page.
    if (bytes > std::numeric_limits<std::size_t>::max() / 2) {
        ++failures;
        return {};
    }
    const auto page_bytes = std::bit_ceil(std::max(bytes, min_page));
    auto &page = pages_.emplace_back();
    auto &block = page.storage;
    if (!block.create(*params_context_, "frame params overflow", page_bytes,
                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, upload_memory()) ||
        !block.mapped || !block.address) {
        block.destroy_now(*params_context_);
        pages_.pop_back();
        ++failures;
        return {};
    }
    page.used = bytes;
    extra_used_ += bytes;
    peak = std::max(peak, used());
    return {static_cast<std::uint8_t *>(block.mapped), 0, block.address};
}

std::size_t MappedRingBuffer::total_capacity() const noexcept {
    auto total = capacity;
    for (const auto &page : pages_) total += static_cast<std::size_t>(page.storage.size);
    return total;
}

bool MappedRingBuffer::owns(VkDeviceAddress address) const noexcept {
    if (address >= device_address && address - device_address < capacity) return true;
    for (const auto &page : pages_)
        if (address >= page.storage.address && address - page.storage.address < page.storage.size) return true;
    return false;
}

bool MappedRingBuffer::holds(VkDeviceAddress address, std::size_t bytes) const noexcept {
    const auto contains = [&](VkDeviceAddress base, std::size_t size) {
        return address >= base && bytes <= size && address - base <= size - bytes;
    };
    if (contains(device_address, offset)) return true;
    for (const auto &page : pages_)
        if (contains(page.storage.address, page.used)) return true;
    return false;
}

} // namespace mhf::psp::vk
