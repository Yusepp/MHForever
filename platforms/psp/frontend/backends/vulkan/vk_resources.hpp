#pragma once

// GPU images and buffers that own their VMA memory, and the queue that destroys them once the GPU is done with them.
//
// Ownership rules:
// - An Image or Buffer is the only owner of its handles. It moves but never copies; a moved-from owner is empty.
// - Ownership ends in exactly one of two explicit ways:
//     retirer.retire(x, ..., safe_after)  The GPU may still use x. Its handles are destroyed once the graphics
//                                         timeline reaches safe_after. The normal path for anything a command
//                                         buffer has seen.
//     x.destroy_now(ctx, ...)             Nothing on the GPU can use x: shutdown after wait_idle, or x never
//                                         reached a command buffer.
// - The destructor frees nothing: it has no device, and freeing at scope exit could race the GPU. It reports an owner
//   that still holds handles, because that is a leak.
// - Raw handles and bindless slots read from an owner are borrows. They stay valid until the owner is retired or
//   destroyed; whoever retires it also clears the copies it knows about (VkBackend::retire_image).

#include "vk_context.hpp"

#include <cstdint>
#include <utility>
#include <vector>

namespace mhf::psp::vk {

class BindlessDescriptors;

// The value the command buffer being recorded signals when it is submitted. An object that only that recording uses
// is unused once the timeline reaches it. Guest and native recordings never overlap: the guest one is submitted
// before a native one starts (VkBackend::render_native_camera), and each submit signals the next value.
[[nodiscard]] inline std::uint64_t after_recording(const Context &ctx) noexcept {
    // When hardware async compute is enabled, a native frame splits into pre_cmd (+1) -> async_cmd -> main cmd (+2),
    // so waiting for +2 guarantees both the async compute work and the main frame have completed before destruction.
    return ctx.graphics_timeline_value + (ctx.has_async_compute() ? 2u : 1u);
}

// Retained scenes (the current, older and newer snapshots) record bindless slots again in later submissions, across
// about two real frames plus the submits in between. An image whose slot a retained scene can hold stays alive this
// many submissions after it is retired. Set in fd09105 after GPUVM faults from earlier retirement; keep it unless the
// scene texture leases (VkBackend::leased_scene_textures) come to cover render targets too.
inline constexpr std::uint64_t kRetainedSceneSubmits = 7u;
[[nodiscard]] inline std::uint64_t after_retained_scenes(const Context &ctx) noexcept {
    return ctx.graphics_timeline_value + kRetainedSceneSubmits;
}

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE; // none for transfer-only images
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED; // kept by the code that records transitions
    std::uint32_t width = 0, height = 0, depth = 1, mip_levels = 1;
    std::uint32_t bindless_slot = 0; // 0 = none

    Image() = default;
    Image(const Image &) = delete;
    Image &operator=(const Image &) = delete;
    Image(Image &&other) noexcept { *this = std::move(other); }
    Image &operator=(Image &&other) noexcept;
    ~Image();

    [[nodiscard]] bool empty() const noexcept {
        return image == VK_NULL_HANDLE && view == VK_NULL_HANDLE && bindless_slot == 0u;
    }

    // A 2D image with a view over all its mips. `desc` given and a sampled usage: also a bindless slot. Transfer-only
    // usage: no view. `name` labels the allocation in VMA statistics (MHF_TRACE=memory). On failure nothing is kept.
    bool create(const Context &ctx, BindlessDescriptors *desc, const char *name, std::uint32_t w, std::uint32_t h,
                VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags asp, std::uint32_t mips = 1,
                VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT, bool opaque_alpha = false);
    // Any image the 2D form does not cover (3D volumes, other view types). The view covers every mip and layer.
    bool create(const Context &ctx, BindlessDescriptors *desc, const char *name, const VkImageCreateInfo &info,
                VkImageViewType view_type, VkImageAspectFlags asp = VK_IMAGE_ASPECT_COLOR_BIT,
                bool opaque_alpha = false);
    // Only when no submitted or recorded work can still use the image.
    void destroy_now(const Context &ctx, BindlessDescriptors *desc) noexcept;
};

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    VkDeviceAddress address = 0; // with VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
    void *mapped = nullptr;      // with VMA_ALLOCATION_CREATE_MAPPED_BIT
    VkDeviceSize size = 0;

    Buffer() = default;
    Buffer(const Buffer &) = delete;
    Buffer &operator=(const Buffer &) = delete;
    Buffer(Buffer &&other) noexcept { *this = std::move(other); }
    Buffer &operator=(Buffer &&other) noexcept;
    ~Buffer();

    [[nodiscard]] bool empty() const noexcept { return buffer == VK_NULL_HANDLE; }

    // `memory` chooses the VMA memory as at any vmaCreateBuffer call. On failure nothing is kept.
    bool create(const Context &ctx, const char *name, VkDeviceSize bytes, VkBufferUsageFlags usage,
                const VmaAllocationCreateInfo &memory);
    // Only when no submitted or recorded work can still use the buffer.
    void destroy_now(const Context &ctx) noexcept;
};

// Host-visible memory the CPU writes in order (uploads, staging); `mapped` is set.
[[nodiscard]] inline VmaAllocationCreateInfo upload_memory() noexcept {
    VmaAllocationCreateInfo info{};
    info.usage = VMA_MEMORY_USAGE_AUTO;
    info.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    info.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    return info;
}

// Host-visible memory the CPU reads after the GPU wrote it (readbacks); `mapped` is set. Invalidate before reading.
[[nodiscard]] inline VmaAllocationCreateInfo readback_memory() noexcept {
    VmaAllocationCreateInfo info{};
    info.usage = VMA_MEMORY_USAGE_AUTO;
    info.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    return info;
}

// Memory only the GPU touches.
[[nodiscard]] inline VmaAllocationCreateInfo device_memory() noexcept {
    VmaAllocationCreateInfo info{};
    info.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    return info;
}

// Destroys retired images, buffers and acceleration structures once the graphics timeline passes their value.
// Owned by VkBackend and used under its render_access_mutex_, like every other recording state.
class Retirer {
public:
    Retirer() = default;
    Retirer(const Retirer &) = delete;
    Retirer &operator=(const Retirer &) = delete;
    ~Retirer();

    // Each retire takes the handles and leaves the owner empty. An image's bindless slot is freed at the same value.
    void retire(Image &image, BindlessDescriptors *desc, std::uint64_t safe_after);
    void retire(Buffer &buffer, std::uint64_t safe_after);
    // An acceleration structure and the buffer that stores it.
    void retire(VkAccelerationStructureKHR &structure, Buffer &storage, std::uint64_t safe_after);

    // Destroys what the GPU has finished with; `completed` is the graphics timeline's current value.
    void collect(const Context &ctx, std::uint64_t completed);
    // Shutdown, after wait_idle.
    void drain(const Context &ctx) { collect(ctx, UINT64_MAX); }

private:
    struct Retired {
        std::uint64_t safe_after = 0;
        VkAccelerationStructureKHR structure = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkImage image = VK_NULL_HANDLE;
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation alloc = VK_NULL_HANDLE;
    };
    std::vector<Retired> retired_;
};

// MHF_TRACE=memory: one line per allocation name with its count and size, then the VMA block totals.
void print_memory_by_name(const Context &ctx);

} // namespace mhf::psp::vk
