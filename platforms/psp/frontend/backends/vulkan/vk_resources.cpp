#include "vk_resources.hpp"

#include "vk_descriptors.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>

namespace mhf::psp::vk {

namespace {

void report_leak(const char *kind) noexcept {
    std::fprintf(stderr, "[vk] leak: a GPU %s owner was destroyed without retire or destroy_now\n", kind);
}

void name_allocation(const Context &ctx, VmaAllocation alloc, const char *name) noexcept {
    if (name != nullptr) vmaSetAllocationName(ctx.allocator, alloc, name);
}

} // namespace

Image &Image::operator=(Image &&other) noexcept {
    if (this == &other) return *this;
    if (!empty()) report_leak("image");
    image = std::exchange(other.image, VK_NULL_HANDLE);
    alloc = std::exchange(other.alloc, VK_NULL_HANDLE);
    view = std::exchange(other.view, VK_NULL_HANDLE);
    format = other.format;
    aspect = other.aspect;
    layout = std::exchange(other.layout, VK_IMAGE_LAYOUT_UNDEFINED);
    width = other.width;
    height = other.height;
    depth = other.depth;
    mip_levels = other.mip_levels;
    bindless_slot = std::exchange(other.bindless_slot, 0u);
    return *this;
}

Image::~Image() {
    if (!empty()) report_leak("image");
}

bool Image::create(const Context &ctx, BindlessDescriptors *desc, const char *name, std::uint32_t w, std::uint32_t h,
                   VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags asp, std::uint32_t mips,
                   VkSampleCountFlagBits samples, bool opaque_alpha) {
    VkImageCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = fmt;
    info.extent = {w, h, 1};
    info.mipLevels = mips;
    info.arrayLayers = 1;
    info.samples = samples;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
    return create(ctx, desc, name, info, VK_IMAGE_VIEW_TYPE_2D, asp, opaque_alpha);
}

bool Image::create(const Context &ctx, BindlessDescriptors *desc, const char *name, const VkImageCreateInfo &info,
                   VkImageViewType view_type, VkImageAspectFlags asp, bool opaque_alpha) {
    if (!empty()) report_leak("image");
    view = VK_NULL_HANDLE;
    bindless_slot = 0;
    layout = VK_IMAGE_LAYOUT_UNDEFINED;
    const VmaAllocationCreateInfo memory = device_memory();
    if (vmaCreateImage(ctx.allocator, &info, &memory, &image, &alloc, nullptr) != VK_SUCCESS) {
        image = VK_NULL_HANDLE;
        alloc = VK_NULL_HANDLE;
        return false;
    }
    name_allocation(ctx, alloc, name);
    format = info.format;
    aspect = asp;
    width = info.extent.width;
    height = info.extent.height;
    depth = info.extent.depth;
    mip_levels = info.mipLevels;

    // A blit or readback scratch image only needs the image handle.
    constexpr VkImageUsageFlags transfer = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if ((info.usage & ~transfer) == 0) return true;

    VkImageViewCreateInfo view_info{};
    view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view_info.image = image;
    view_info.viewType = view_type;
    view_info.format = info.format;
    view_info.subresourceRange = {asp, 0, info.mipLevels, 0, info.arrayLayers};
    // Sampled as a displayed picture (killcam): the stored alpha holds renderer data, not coverage.
    if (opaque_alpha) view_info.components.a = VK_COMPONENT_SWIZZLE_ONE;
    if (vkCreateImageView(ctx.device, &view_info, nullptr, &view) != VK_SUCCESS) {
        view = VK_NULL_HANDLE;
        destroy_now(ctx, nullptr);
        return false;
    }
    if (desc && (info.usage & VK_IMAGE_USAGE_SAMPLED_BIT)) {
        bindless_slot = desc->allocate_texture(ctx, view);
        if (bindless_slot == 0u) {
            destroy_now(ctx, nullptr);
            return false;
        }
    }
    return true;
}

void Image::destroy_now(const Context &ctx, BindlessDescriptors *desc) noexcept {
    if (desc) desc->free_texture(bindless_slot, 0);
    bindless_slot = 0;
    if (view != VK_NULL_HANDLE) vkDestroyImageView(ctx.device, view, nullptr);
    if (image != VK_NULL_HANDLE) vmaDestroyImage(ctx.allocator, image, alloc);
    view = VK_NULL_HANDLE;
    image = VK_NULL_HANDLE;
    alloc = VK_NULL_HANDLE;
    format = VK_FORMAT_UNDEFINED;
    layout = VK_IMAGE_LAYOUT_UNDEFINED;
    width = 0;
    height = 0;
    depth = 1;
    mip_levels = 1;
}

Buffer &Buffer::operator=(Buffer &&other) noexcept {
    if (this == &other) return *this;
    if (!empty()) report_leak("buffer");
    buffer = std::exchange(other.buffer, VK_NULL_HANDLE);
    alloc = std::exchange(other.alloc, VK_NULL_HANDLE);
    address = std::exchange(other.address, 0u);
    mapped = std::exchange(other.mapped, nullptr);
    size = std::exchange(other.size, 0u);
    return *this;
}

Buffer::~Buffer() {
    if (!empty()) report_leak("buffer");
}

bool Buffer::create(const Context &ctx, const char *name, VkDeviceSize bytes, VkBufferUsageFlags usage,
                    const VmaAllocationCreateInfo &memory) {
    if (!empty()) report_leak("buffer");
    address = 0;
    mapped = nullptr;
    size = 0;
    VkBufferCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    info.size = bytes;
    info.usage = usage;
    const std::uint32_t shared_qfs[2] = {ctx.families.graphics, ctx.families.compute};
    constexpr VkBufferUsageFlags kAsyncShared =
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;
    if (ctx.families.has_dedicated_compute() && (usage & kAsyncShared) != 0u) {
        info.sharingMode = VK_SHARING_MODE_CONCURRENT;
        info.queueFamilyIndexCount = 2u;
        info.pQueueFamilyIndices = shared_qfs;
    } else {
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    }
    VmaAllocationInfo allocated{};
    if (vmaCreateBuffer(ctx.allocator, &info, &memory, &buffer, &alloc, &allocated) != VK_SUCCESS) {
        buffer = VK_NULL_HANDLE;
        alloc = VK_NULL_HANDLE;
        return false;
    }
    name_allocation(ctx, alloc, name);
    size = bytes;
    mapped = allocated.pMappedData;
    if (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) {
        const VkBufferDeviceAddressInfo address_info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, buffer};
        address = vkGetBufferDeviceAddress(ctx.device, &address_info);
    }
    return true;
}

void Buffer::destroy_now(const Context &ctx) noexcept {
    if (buffer != VK_NULL_HANDLE) vmaDestroyBuffer(ctx.allocator, buffer, alloc);
    buffer = VK_NULL_HANDLE;
    alloc = VK_NULL_HANDLE;
    address = 0;
    mapped = nullptr;
    size = 0;
}

Retirer::~Retirer() {
    if (!retired_.empty()) report_leak("retirement queue");
}

void Retirer::retire(Image &image, BindlessDescriptors *desc, std::uint64_t safe_after) {
    if (desc) desc->free_texture(image.bindless_slot, safe_after);
    image.bindless_slot = 0;
    if (image.image != VK_NULL_HANDLE || image.view != VK_NULL_HANDLE)
        retired_.push_back({safe_after, VK_NULL_HANDLE, image.view, image.image, VK_NULL_HANDLE, image.alloc});
    image.view = VK_NULL_HANDLE;
    image.image = VK_NULL_HANDLE;
    image.alloc = VK_NULL_HANDLE;
    image.format = VK_FORMAT_UNDEFINED;
    image.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    image.width = 0;
    image.height = 0;
    image.depth = 1;
    image.mip_levels = 1;
}

void Retirer::retire(Buffer &buffer, std::uint64_t safe_after) {
    if (buffer.buffer != VK_NULL_HANDLE)
        retired_.push_back({safe_after, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, buffer.buffer, buffer.alloc});
    buffer.buffer = VK_NULL_HANDLE;
    buffer = Buffer{};
}

void Retirer::retire(VkAccelerationStructureKHR &structure, Buffer &storage, std::uint64_t safe_after) {
    if (structure != VK_NULL_HANDLE || storage.buffer != VK_NULL_HANDLE)
        retired_.push_back({safe_after, structure, VK_NULL_HANDLE, VK_NULL_HANDLE, storage.buffer, storage.alloc});
    structure = VK_NULL_HANDLE;
    storage.buffer = VK_NULL_HANDLE;
    storage = Buffer{};
}

void Retirer::collect(const Context &ctx, std::uint64_t completed) {
    // Children before parents: the structure and the view before the memory they live in.
    std::erase_if(retired_, [&](const Retired &r) {
        if (r.safe_after > completed) return false;
        if (r.structure != VK_NULL_HANDLE) vkDestroyAccelerationStructureKHR(ctx.device, r.structure, nullptr);
        if (r.view != VK_NULL_HANDLE) vkDestroyImageView(ctx.device, r.view, nullptr);
        if (r.image != VK_NULL_HANDLE) vmaDestroyImage(ctx.allocator, r.image, r.alloc);
        if (r.buffer != VK_NULL_HANDLE) vmaDestroyBuffer(ctx.allocator, r.buffer, r.alloc);
        return true;
    });
}

void print_memory_by_name(const Context &ctx) {
    char *json = nullptr;
    vmaBuildStatsString(ctx.allocator, &json, VK_TRUE);
    if (json == nullptr) return;
    // Every allocation in the detailed map is an object {"Type": ..., "Size": N, ..., "Name": "..."}; free ranges
    // have the type "FREE" and no name.
    struct Total {
        std::uint64_t bytes = 0;
        std::uint32_t count = 0;
    };
    std::map<std::string, Total> totals;
    const std::string_view text(json);
    for (std::size_t at = text.find("\"Size\""); at != std::string_view::npos; at = text.find("\"Size\"", at + 6u)) {
        const std::size_t open = text.rfind('{', at);
        const std::size_t close = text.find('}', at);
        if (open == std::string_view::npos || close == std::string_view::npos) break;
        const std::string_view head = text.substr(open, at - open);
        if (head.find("\"Type\"") == std::string_view::npos || head.find("\"FREE\"") != std::string_view::npos)
            continue;
        const std::string_view object = text.substr(at, close - at);
        const std::uint64_t bytes = std::strtoull(json + text.find(':', at) + 1u, nullptr, 10);
        std::string name = "(unnamed)";
        if (const std::size_t key = object.find("\"Name\""); key != std::string_view::npos) {
            const std::size_t begin = object.find('"', object.find(':', key)) + 1u;
            name = std::string(object.substr(begin, object.find('"', begin) - begin));
        }
        auto &total = totals[name];
        total.bytes += bytes;
        ++total.count;
    }
    vmaFreeStatsString(ctx.allocator, json);

    std::vector<std::pair<std::string, Total>> sorted(totals.begin(), totals.end());
    std::ranges::sort(sorted, [](const auto &a, const auto &b) { return a.second.bytes > b.second.bytes; });
    for (const auto &[name, total] : sorted) {
        std::fprintf(stderr, "[vk][memory] %-28s count=%-5u mb=%.1f\n", name.c_str(), total.count,
                     static_cast<double>(total.bytes) / (1024.0 * 1024.0));
    }
    VmaTotalStatistics stats{};
    vmaCalculateStatistics(ctx.allocator, &stats);
    // Unused block space shows per memory type: device-local slack and host-visible slack have different causes.
    const VkPhysicalDeviceMemoryProperties *props = nullptr;
    vmaGetMemoryProperties(ctx.allocator, &props);
    for (std::uint32_t type = 0; type < props->memoryTypeCount; ++type) {
        const VmaStatistics &s = stats.memoryType[type].statistics;
        if (s.blockCount == 0) continue;
        std::fprintf(stderr, "[vk][memory] type=%u flags=0x%x allocations=%u allocated_mb=%.1f blocks=%u blocks_mb=%.1f\n",
                     type, props->memoryTypes[type].propertyFlags, s.allocationCount,
                     static_cast<double>(s.allocationBytes) / (1024.0 * 1024.0), s.blockCount,
                     static_cast<double>(s.blockBytes) / (1024.0 * 1024.0));
    }
    std::fprintf(stderr, "[vk][memory] total allocated_mb=%.1f blocks_mb=%.1f blocks=%u\n",
                 static_cast<double>(stats.total.statistics.allocationBytes) / (1024.0 * 1024.0),
                 static_cast<double>(stats.total.statistics.blockBytes) / (1024.0 * 1024.0),
                 stats.total.statistics.blockCount);
}

} // namespace mhf::psp::vk
