#include "backends/vulkan/vk_buffers.hpp"
#include "backends/vulkan/vk_descriptors.hpp"
#include "backends/vulkan/vk_interpolate.hpp"
#include "backends/vulkan/vk_lighting.hpp"
#include "backends/vulkan/vk_pipelines.hpp"
#include "check.hpp"

#include <SDL3/SDL.h>

#include <memory>

namespace vk = mhf::psp::vk;

// Fail the second fullscreen pipeline, after the first one has already been created.
static PFN_vkCreateGraphicsPipelines create_pipelines;
static unsigned attempts;
static VKAPI_ATTR VkResult VKAPI_CALL fail_overlay(VkDevice device, VkPipelineCache cache, std::uint32_t count,
                                                  const VkGraphicsPipelineCreateInfo *infos,
                                                  const VkAllocationCallbacks *allocator, VkPipeline *pipes) {
    if (++attempts == 2) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return create_pipelines(device, cache, count, infos, allocator, pipes);
}

static void check_swapchain_pipelines(const vk::Context &ctx) {
    vk::BindlessDescriptors descriptors;
    vk::Pipelines pipelines;
    constexpr auto format = VK_FORMAT_R8G8B8A8_UNORM;
    const bool ready = descriptors.init(ctx) && pipelines.init(ctx, descriptors.layout(), format);
    MHF_CHECK(ready);
    if (ready) {
        const auto present = pipelines.present_pipe;
        const auto overlay = pipelines.overlay_pipe;
        {
            struct Restore {
                ~Restore() noexcept { vkCreateGraphicsPipelines = create_pipelines; }
            } restore;
            create_pipelines = vkCreateGraphicsPipelines;
            vkCreateGraphicsPipelines = fail_overlay;
            MHF_CHECK(pipelines.rebuild_swapchain_pipelines(ctx, format));
            MHF_CHECK(attempts == 0);
            attempts = 0;
            MHF_CHECK(!pipelines.rebuild_swapchain_pipelines(ctx, VK_FORMAT_B8G8R8A8_UNORM));
            MHF_CHECK(attempts == 2);
            MHF_CHECK(pipelines.present_pipe == present && pipelines.overlay_pipe == overlay);
        }
        MHF_CHECK(pipelines.rebuild_swapchain_pipelines(ctx, VK_FORMAT_B8G8R8A8_UNORM));
    }
    pipelines.shutdown(ctx);
    descriptors.shutdown(ctx);
}

// A scene over the initial size gets a bigger output, and only for its own slot.
static void check_native_vertex_growth(const vk::Context &ctx) {
    constexpr auto initial = vk::GpuInterpolator::kInitialVertices;
    vk::GpuInterpolator native;
    vk::Retirer retirer;
    const bool ready = native.init(ctx);
    MHF_CHECK(ready);
    if (ready) {
        const auto first = native.out_vertex_buffer(0), other = native.out_vertex_buffer(1);
        MHF_CHECK(native.reserve(ctx, retirer, 0, initial, 1) && native.out_vertex_buffer(0) == first);
        MHF_CHECK(native.reserve(ctx, retirer, 0, initial + 1, 1) && native.out_vertex_buffer(0) != first);
        MHF_CHECK(native.capacity(0) > initial && native.out_motion_address(0) != 0);
        MHF_CHECK(native.capacity(1) == initial && native.out_vertex_buffer(1) == other);
        const auto grown = native.out_vertex_buffer(0);
        MHF_CHECK(native.reserve(ctx, retirer, 0, 3, 2) && native.out_vertex_buffer(0) == grown);
    }
    retirer.drain(ctx);
    native.shutdown(ctx);
}

static int check_buffers(const vk::Context &ctx) {
    constexpr std::size_t transform_bytes = 8070 * sizeof(vk::DrawTransform);
    constexpr std::size_t bone_bytes = 2589 * sizeof(vk::BonePaletteGpu);
    constexpr std::size_t lighting_bytes = sizeof(vk::LightingComputeParams) * vk::LightingPipeline::kParamSlotsPerDispatch;
    constexpr std::size_t hud_bytes = sizeof(vk::DrawParams);
    vk::MappedRingBuffer params;
    constexpr std::size_t mib = 1024 * 1024;
    if (!params.create(ctx, "test parameters", 4 * mib, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) return EXIT_FAILURE;
    // A dense skinned scene fills the original buffer.
    const auto transforms = params.allocate(transform_bytes);
    const auto bones = params.allocate(bone_bytes);
    const auto draws = params.allocate(params.capacity - params.used());
    MHF_CHECK(transforms.ptr && bones.ptr && draws.ptr);
    const auto lighting = params.allocate(lighting_bytes);
    MHF_CHECK(lighting.ptr && params.holds(lighting.address, lighting_bytes));
    if (lighting.ptr) lighting.ptr[0] = 42;
    const auto larger = params.allocate(5 * mib);
    MHF_CHECK(larger.ptr && params.holds(larger.address, 5 * mib));
    const auto hud = params.allocate(hud_bytes);
    MHF_CHECK(hud.ptr && params.holds(hud.address, hud_bytes));
    MHF_CHECK(params.holds(bones.address, bone_bytes));
    MHF_CHECK(lighting.ptr && lighting.ptr[0] == 42);
    MHF_CHECK(hud.address != lighting.address);
    MHF_CHECK(params.used() == 9 * mib + lighting_bytes + hud_bytes);
    const auto capacity = params.total_capacity();
    MHF_CHECK(capacity >= params.peak && params.peak == params.used());
    MHF_CHECK(params.failures == 0);
    const vk::RingRef ref{&params, params.generation, lighting.address};
    MHF_CHECK(ref.in(params) == lighting.address);
    params.reset();
    MHF_CHECK(params.owns(lighting.address));
    MHF_CHECK(!params.holds(lighting.address, lighting_bytes));
    MHF_CHECK(ref.in(params) == 0);
    MHF_CHECK(params.allocate(4 * mib).address == transforms.address);
    MHF_CHECK(params.allocate(lighting_bytes).address == lighting.address);
    MHF_CHECK(params.allocate(5 * mib).address == larger.address);
    MHF_CHECK(params.total_capacity() == capacity);
    MHF_CHECK(!params.allocate(16, 0).ptr);
    MHF_CHECK(!params.allocate(SIZE_MAX).ptr);
    MHF_CHECK(params.failures == 2);
    const vk::RingRef current{&params, params.generation, lighting.address};
    params.destroy(ctx);
    MHF_CHECK(current.in(params) == 0);
    MHF_CHECK(!params.owns(lighting.address));

    // Offset-based uploads carry the buffer their offset is into, for the ring and for overflow pages.
    if (!params.create(ctx, "test vertices", 1024, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) return EXIT_FAILURE;
    const auto exact = params.allocate(1024);
    MHF_CHECK(exact.ptr && exact.buffer == params.buffer && exact.offset == 0);
    const auto spilled = params.allocate(16);
    MHF_CHECK(spilled.ptr && spilled.buffer && spilled.buffer != params.buffer && spilled.offset == 0);
    const auto next = params.allocate(16);
    MHF_CHECK(next.buffer == spilled.buffer && next.offset == 16);
    MHF_CHECK(params.total_capacity() == 1024 + mib && params.failures == 0);
    // A page stays while frames use it, and goes once they have not for a while.
    for (unsigned i = 0; i < 2 * vk::MappedRingBuffer::kIdleResets; ++i) {
        params.reset();
        MHF_CHECK(params.allocate(1024).ptr && params.allocate(16).buffer == spilled.buffer);
    }
    for (unsigned i = 0; i <= vk::MappedRingBuffer::kIdleResets; ++i) params.reset();
    MHF_CHECK(params.total_capacity() == 1024);
    MHF_CHECK(params.allocate(2048).ptr && params.failures == 0);
    params.destroy(ctx);
    check_native_vertex_growth(ctx);
    check_swapchain_pipelines(ctx);
    return mhf::test::finish("Vulkan buffers");
}

int main() {
    // Every anisotropy choice has its own sampler, below the comparison sampler; without mip levels there is one.
    using Descriptors = mhf::psp::vk::BindlessDescriptors;
    std::uint32_t last = Descriptors::sampler_index(true, false, true, true, 16);
    MHF_CHECK(last == Descriptors::sampler_index(true, false, true, true, 1));
    for (const int anisotropy : {1, 2, 4, 8, 16}) {
        const auto index = Descriptors::sampler_index(true, true, true, true, anisotropy);
        MHF_CHECK(index > last && index < Descriptors::kShadowCompareSampler);
        last = index;
    }
    if (!SDL_Init(SDL_INIT_VIDEO)) return 77;
    struct Quit {
        ~Quit() noexcept { SDL_Quit(); }
    } quit;
    const auto destroy_window = [](SDL_Window *window) noexcept { SDL_DestroyWindow(window); };
    std::unique_ptr<SDL_Window, decltype(destroy_window)> window(
        SDL_CreateWindow("Vulkan buffers", 64, 64, SDL_WINDOW_HIDDEN | SDL_WINDOW_VULKAN));
    if (!window) return 77;

    vk::Context ctx;
    const int result = ctx.init(window.get()) ? check_buffers(ctx) : 77;
    ctx.shutdown();
    return result;
}
