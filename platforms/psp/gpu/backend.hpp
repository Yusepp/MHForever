#pragma once

// Hardware drawing behind the GE (docs/05-runtime-hle.md §6).
//
// The Ge class keeps doing everything the PSP does before rasterization (list processing, vertex decoding,
// transform, lighting, near-plane clipping, viewport mapping). With a backend installed, the resulting screen-space
// primitives go to the backend instead of the software rasterizer; the backend reads the rest of the draw state
// (textures, blending, tests, framebuffer) from the GE registers through the Ge it is given.

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>

namespace mhf::psp::gpu {

struct DrawCommandTag {
    std::uint32_t begin{}, end{};
    std::uint64_t tag{};
};

class Ge;
struct Vertex;

// What a drawing command is, for frame interpolation: what it reads (its identity from one frame to the next) and the
// matrices it is drawn with (column-major, as the GE holds them: world and view 4x3, the projection 4x4).
struct DrawInfo {
    std::uint32_t vertex_address{}, index_address{}, vertex_type{}, texture_address{}, count{};
    // The layer the draw is in, for a display list that starts with a table of layers (how Monster Hunter sorts its
    // 2D, see Ge::run): the entry it was reached from. kNoLayer before the first of them, or without a table.
    std::uint32_t layer{kNoLayer};
    static constexpr std::uint32_t kNoLayer = 0xFFFFu;
    std::uint8_t primitive{};
    bool through{}; // 2D: screen coordinates, no matrices
    bool clear{};   // clear mode
    bool skip_interp{}; // RT64-style SkipAll flag: snap cleanly on cuts, teleports, or spawns
    std::uint64_t actor_tag{}; // Optional deterministic object/actor ID (0 = heuristic matching)
    std::uint32_t target{}; // the framebuffer drawn into (its offset in VRAM)
    std::array<float, 12> world{}, view{};
    std::array<float, 16> projection{};
    std::array<float, 8> viewport{}; // x, y, z scale; x, y, z centre; the screen offset x, y
    std::uint8_t bone_count{};       // 0 = not skinned, 1..8 = active GE bone matrices
    std::array<std::array<float, 12>, 8> bones; // uninitialized when bone_count == 0 to avoid 384B zero-fill per draw
    // Non-zero content+state key for static 3D terrain draws eligible for cross-frame decode caching.
    std::uint64_t static_cache_key{};
};

class Backend {
public:
    virtual ~Backend() = default;

    // Screen-space vertices: x, y in framebuffer pixels, z in 0..65535, w = 1/w for perspective correction (1 in
    // through mode), u, v normalized (through mode: texels), colors 0..255, fog 0..1.
    virtual void triangle(const Ge &ge, const Vertex &a, const Vertex &b, const Vertex &c) = 0;
    // A 3D triangle as the GE has it before clipping and culling (clip-space vertices, with their world positions),
    // for frame interpolation; returns true if the backend consumed the world-space triangle directly and does not
    // need GE near-plane clipping, viewport projection, or triangle().
    virtual bool triangle_unclipped(const Ge &ge, const Vertex &a, const Vertex &b, const Vertex &c) {
        (void)ge;
        (void)a;
        (void)b;
        (void)c;
        return false;
    }
    // When false, Ge::transform skips view/proj clip-coordinate math on 3D draws (recomputing lazily only if
    // triangle_unclipped returns false).
    [[nodiscard]] virtual bool wants_clip_coords(std::uint32_t target, bool through, bool clear) const noexcept {
        (void)target;
        (void)through;
        (void)clear;
        return true;
    }
    // True if the backend holds the decoded vertices of `key`, for a replay_static_draw that follows (GE thread).
    [[nodiscard]] virtual bool find_static_draw(std::uint64_t key) noexcept {
        (void)key;
        return false;
    }
    // Replay a cached static 3D draw directly into the backend, skipping CPU vertex decode, transform, and lighting.
    virtual bool replay_static_draw(const Ge &ge, const DrawInfo &draw, std::uint64_t key) {
        (void)ge;
        (void)draw;
        (void)key;
        return false;
    }
    // A drawing command starts (called even when nothing of it reaches the screen).
    virtual void draw_started(const DrawInfo &draw) { (void)draw; }
    // Axis-aligned rectangle between two corners; color, depth and fog come from `b`.
    virtual void sprite(const Ge &ge, const Vertex &a, const Vertex &b) = 0;
    // A block transfer (GE copy between memory rectangles) has been performed in guest memory.
    virtual void block_transfer(std::uint32_t src, std::uint32_t src_stride, std::uint32_t sx, std::uint32_t sy,
                                std::uint32_t dst, std::uint32_t dst_stride, std::uint32_t dx, std::uint32_t dy,
                                std::uint32_t width, std::uint32_t height, std::uint32_t bytes_per_pixel) = 0;
    // Claim a pending renderer handoff while holding the recording lease, before CPU-only decoding.
    [[nodiscard]] virtual bool try_yield_vertex_decode() { return false; }
    // Bracket backend access for a decoded list or stalled list segment, through its flush.
    virtual void begin_list_recording() {}
    virtual void end_list_recording() {}
    // The current display list has ended (or stalled): submit pending work.
    virtual void flush() = 0;
    // The game-tagged world list was decoded. Its source is the flip at enqueue.
    virtual void world_list_completed(std::uint64_t source) { (void)source; }
    // The game asked to show the framebuffer at `address` (VRAM, as given to sceDisplaySetFrameBuf).
    virtual void present(std::uint32_t address, std::uint32_t stride, std::uint32_t pixel_format,
                         std::uint64_t guest_flip) = 0;

    // For backends that show more than one picture per flip (frame interpolation): when `tick` should be called next
    // (on the steady clock), or nothing. Called on the thread that owns the backend, between display lists.
    [[nodiscard]] virtual std::optional<std::chrono::steady_clock::time_point> next_wakeup() const { return std::nullopt; }
    virtual void tick() {}
};

} // namespace mhf::psp::gpu
