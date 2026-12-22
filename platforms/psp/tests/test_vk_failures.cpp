// The Vulkan backend under injected errors, driven through its public interface. It must stop when a GPU wait fails:
// a failed wait does not prove that submitted work finished, so nothing it protected may be reset, read or replaced.

#include "backends/vulkan/vk_backend.hpp"
#include "backends/vulkan/vk_context.hpp"
#include "check.hpp"
#include "ge.hpp"

#include <SDL3/SDL.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>

namespace {

using mhf::psp::LiveSettings;
namespace gpu = mhf::psp::gpu;

constexpr VkResult kInjected = VK_ERROR_OUT_OF_HOST_MEMORY;
constexpr std::uint32_t kRam = 0x08800000u;
constexpr std::uint32_t kList = kRam, kVertices = kRam + 0x1000u, kReadback = kRam + 0x10000u;

// Replaces the volk entry points used around a wait, and counts what runs after the injected failure.
struct Faults {
    static inline PFN_vkWaitSemaphores wait_semaphores;
    static inline PFN_vkDeviceWaitIdle device_wait_idle;
    static inline PFN_vkResetCommandPool reset_pool;
    static inline PFN_vkQueueSubmit2 submit;
    static inline PFN_vkCreateSwapchainKHR create_swapchain;
    static inline std::atomic<bool> fail_wait, fail_idle;
    static inline std::atomic<unsigned> failures, submits_before, resets_after, submits_after, swapchains_after;

    static VKAPI_ATTR VkResult VKAPI_CALL on_wait(VkDevice device, const VkSemaphoreWaitInfo *info,
                                                  std::uint64_t timeout) {
        // The watch threads poll with a bounded timeout; only unbounded waits protect resources.
        if (timeout != UINT64_MAX || !fail_wait) return wait_semaphores(device, info, timeout);
        ++failures;
        return kInjected;
    }
    static VKAPI_ATTR VkResult VKAPI_CALL on_idle(VkDevice device) {
        if (!fail_idle) return device_wait_idle(device);
        ++failures;
        return kInjected;
    }
    static VKAPI_ATTR VkResult VKAPI_CALL on_reset(VkDevice device, VkCommandPool pool, VkCommandPoolResetFlags flags) {
        if (failures) ++resets_after;
        return reset_pool(device, pool, flags);
    }
    static VKAPI_ATTR VkResult VKAPI_CALL on_submit(VkQueue queue, std::uint32_t count, const VkSubmitInfo2 *infos,
                                                    VkFence fence) {
        ++(failures ? submits_after : submits_before);
        return submit(queue, count, infos, fence);
    }
    static VKAPI_ATTR VkResult VKAPI_CALL on_swapchain(VkDevice device, const VkSwapchainCreateInfoKHR *info,
                                                       const VkAllocationCallbacks *allocator, VkSwapchainKHR *out) {
        if (failures) ++swapchains_after;
        return create_swapchain(device, info, allocator, out);
    }

    Faults() {
        fail_wait = fail_idle = false;
        failures = submits_before = resets_after = submits_after = swapchains_after = 0;
        wait_semaphores = std::exchange(vkWaitSemaphores, on_wait);
        device_wait_idle = std::exchange(vkDeviceWaitIdle, on_idle);
        reset_pool = std::exchange(vkResetCommandPool, on_reset);
        submit = std::exchange(vkQueueSubmit2, on_submit);
        create_swapchain = std::exchange(vkCreateSwapchainKHR, on_swapchain);
    }
    Faults(const Faults &) = delete;
    Faults &operator=(const Faults &) = delete;
    ~Faults() noexcept {
        vkWaitSemaphores = wait_semaphores;
        vkDeviceWaitIdle = device_wait_idle;
        vkResetCommandPool = reset_pool;
        vkQueueSubmit2 = submit;
        vkCreateSwapchainKHR = create_swapchain;
    }
    static void check_stopped() {
        MHF_CHECK(failures == 1);
        MHF_CHECK(resets_after == 0);
        MHF_CHECK(submits_after == 0);
        MHF_CHECK(swapchains_after == 0);
    }
};

struct Fixture {
    LiveSettings live;
    psprecomp::GuestMemory memory;
    std::unique_ptr<gpu::Backend> backend;
    std::uint64_t flip = 0;

    explicit Fixture(SDL_Window *window)
        : backend((live.window_pixels = 480ull << 32u | 272u,
                   mhf::psp::make_vk_backend(window, 1, memory, false, nullptr, 0, &live))) {}

    [[nodiscard]] bool failed() const { return live.gpu_failed.load(); }
    // A frame the game drew with the CPU: always uploads, so always records.
    void present() { backend->present(0x08900000u, 512u, 3u, ++flip); }
    void present_until_failed() {
        for (int i = 0; i < 8 && !failed(); ++i) {
            present();
            SDL_Delay(5);
        }
        // Later calls must stay harmless.
        present();
        backend->flush();
    }
    // Fills the top left of the framebuffer at VRAM 0 through a real display list.
    void fill(gpu::Ge &ge, std::uint32_t abgr) {
        struct Vertex {
            std::uint32_t color;
            std::int16_t x, y, z, pad;
        };
        const std::array<Vertex, 2> vertices{{{abgr, 0, 0, 0, 0}, {abgr, 64, 64, 0, 0}}};
        std::memcpy(memory.raw_pointer(kVertices, sizeof(vertices)), vertices.data(), sizeof(vertices));
        const auto cmd = [](std::uint32_t op, std::uint32_t data) { return op << 24u | (data & 0xFFFFFFu); };
        const std::array list{
            cmd(0x9C, 0), cmd(0x9D, 512u | 0x04u << 16u), cmd(0xD2, 3), // framebuffer, stride, 8888
            cmd(0xD4, 0), cmd(0xD5, 479u | 271u << 10u),              // scissor
            cmd(0xD3, 1u | 7u << 8u),                                 // clear colour, alpha and depth
            cmd(0x12, 1u << 23u | 2u << 7u | 7u << 2u),               // through, 16-bit positions, 8888 colour
            cmd(0x10, kVertices >> 24u << 16u), cmd(0x01, kVertices), cmd(0x04, 6u << 16u | 2u), // one sprite
            cmd(0x0F, 0), cmd(0x0C, 0)};
        std::memcpy(memory.raw_pointer(kList, sizeof(list)), list.data(), sizeof(list));
        (void)ge.run(kList, 0, [](bool, std::uint32_t) {});
    }
    void read_back() {
        backend->block_transfer(0x04000000u, 512u, 0, 0, kReadback, 512u, 0, 0, 16u, 16u, 4u);
    }
    [[nodiscard]] std::uint32_t ram_pixel() {
        std::uint32_t pixel = 0;
        std::memcpy(&pixel, memory.raw_pointer(kReadback, 4u), 4u);
        return pixel;
    }
};

void check_slot_reuse(SDL_Window *window) {
    Fixture f(window);
    if (!f.backend) return;
    Faults faults;
    for (int i = 0; i < 6; ++i) f.present();
    MHF_CHECK(!f.failed());
    MHF_CHECK(Faults::submits_before > 0);
    Faults::fail_wait = true;
    f.present_until_failed();
    MHF_CHECK(f.failed());
    Faults::check_stopped();
    Faults::fail_wait = false; // teardown waits for real
    f.backend.reset();
}

void check_readback(SDL_Window *window) {
    Fixture f(window);
    if (!f.backend) return;
    gpu::Ge ge(f.memory);
    ge.set_backend(f.backend.get());
    Faults faults;
    f.fill(ge, 0xFF0000FFu);
    f.read_back();
    MHF_CHECK(!f.failed());
    MHF_CHECK((f.ram_pixel() & 0xFFFFFFu) == 0x0000FFu);
    f.fill(ge, 0xFFFF0000u);
    f.read_back();
    MHF_CHECK((f.ram_pixel() & 0xFFFFFFu) == 0xFF0000u);
    f.fill(ge, 0xFF00FF00u);
    f.backend->flush();
    Faults::submits_before = 0;
    Faults::fail_wait = true;
    f.read_back();
    MHF_CHECK(Faults::submits_before == 1); // the copy itself was submitted; its wait failed
    MHF_CHECK(f.failed());
    MHF_CHECK((f.ram_pixel() & 0xFFFFFFu) == 0xFF0000u); // guest memory keeps the last confirmed copy
    f.present();
    Faults::check_stopped();
    Faults::fail_wait = false;
    ge.set_backend(nullptr);
    f.backend.reset();
}

void check_resize(SDL_Window *window) {
    Fixture f(window);
    if (!f.backend) return;
    Faults faults;
    for (int i = 0; i < 4; ++i) f.present();
    MHF_CHECK(!f.failed());
    Faults::fail_idle = true;
    f.live.window_pixels = 640ull << 32u | 360u;
    f.present_until_failed();
    MHF_CHECK(f.failed());
    Faults::check_stopped();
    Faults::fail_idle = false;
    f.backend.reset();
}

} // namespace

int main() {
    if (!SDL_Init(SDL_INIT_VIDEO)) return 77;
    struct Quit {
        ~Quit() noexcept { SDL_Quit(); }
    } quit;
    const auto destroy_window = [](SDL_Window *window) noexcept { SDL_DestroyWindow(window); };
    std::unique_ptr<SDL_Window, decltype(destroy_window)> window(
        SDL_CreateWindow("Vulkan failures", 64, 64, SDL_WINDOW_HIDDEN | SDL_WINDOW_VULKAN));
    if (!window) return 77;
    if (Fixture probe(window.get()); !probe.backend) return 77;

    check_slot_reuse(window.get());
    check_readback(window.get());
    check_resize(window.get());
    return mhf::test::finish("Vulkan failures");
}
