#pragma once

#include <span>

// PSP Graphics Engine: display-list processor and software renderer (docs/05-runtime-hle.md §6).
//
// The software renderer is the reference implementation: it draws straight into guest VRAM, so every framebuffer
// effect a game relies on (render to texture, block transfers, reading back) behaves like the hardware. A Vulkan
// backend will later replace the drawing part behind the same state.

#include "backend.hpp"
#include "psprecomp/guest_memory.hpp"

#include <array>
#include <cstring>
#include <cstdint>
#include <functional>
#include <vector>

namespace mhf::psp::gpu {

struct Matrix43 {
    std::array<float, 12> m{1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0}; // column-major 4x3 (as uploaded)
};
inline void mul43(const Matrix43 &m, const float in[3], float out[3], float w = 1.0f) {
    for (std::size_t i = 0; i < 3u; ++i)
        out[i] = in[0] * m.m[i] + in[1] * m.m[3u + i] + in[2] * m.m[6u + i] + w * m.m[9u + i];
}
struct Matrix44 {
    std::array<float, 16> m{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
};

struct Vertex {
    float x{}, y{}, z{}, w{1};  // clip space (or screen space in through mode)
    float u{}, v{};             // texture coordinates (normalized, or texels in through mode)
    float r{}, g{}, b{}, a{};   // primary color 0..255
    float sr{}, sg{}, sb{};     // secondary (specular) color
    float fog{1};
    // For frame interpolation in backends: the position before the view matrix, and the guest address the vertex was
    // read from (0 when it was made up by clipping, or for lines and points).
    float world[3]{};
    bool has_world{};
    float normal[3]{};
    bool has_normal{};
    std::uint32_t source{};
    // Position and normal as in the vertex buffer (bind pose for skinned draws: weight_count > 0).
    std::uint8_t weight_count{};
    float bind_pos[3]{};
    float bind_normal[3]{};
    float weights[8]{};
};

// Called for SIGNAL and FINISH commands: (is_finish, value).
using ListEvent = std::function<void(bool finish, std::uint32_t value)>;

class Ge {
public:
    explicit Ge(psprecomp::GuestMemory &memory);

    struct ListResult {
        std::uint32_t pc{};
        bool ended{};
        bool stalled{};
    };
    // Executes commands from `pc` until END or until `stall` (0 = none) is reached.
    ListResult run(std::uint32_t pc, std::uint32_t stall, const ListEvent &on_event,
                   std::span<const DrawCommandTag> tags = {});

    // Statistics for logs and tests.
    struct Stats {
        std::uint64_t commands{}, primitives{}, vertices{}, pixels{}, transfers{};
        // Host time inside drawing commands: decoding and transforming vertices, and the rest (assembling primitives,
        // clipping, handing triangles to the backend).
        std::uint64_t transform_ns{}, assemble_ns{};
    };
    [[nodiscard]] const Stats &stats() const noexcept { return stats_; }
    [[nodiscard]] std::uint32_t reg(std::uint32_t cmd) const noexcept { return regs_[cmd & 0xFF]; }
    [[nodiscard]] std::uint32_t list_segment_address() const noexcept { return layers_start_; }
    [[nodiscard]] std::uint32_t command_address() const noexcept { return command_address_; }

    // Hardware drawing: with a backend installed, rasterization goes there instead of guest VRAM.
    void set_backend(Backend *backend) noexcept { backend_ = backend; }
    [[nodiscard]] Backend *backend() const noexcept { return backend_; }

    // The current texture (level 0), for backends.
    struct TextureInfo {
        std::uint32_t address{}, stride{}, format{}, width{}, height{}, bytes{};
        bool swizzled{};
    };
    [[nodiscard]] TextureInfo texture_info() const;
    // Decodes level 0 into width*height ABGR8888 texels (CLUT, swizzling and DXT resolved).
    void decode_texture(std::uint32_t *out) const;
    // Hash of the texture bytes, and of the palette for indexed formats; changes when the texture would look different.
    [[nodiscard]] std::uint64_t texture_hash() const;
    // For texture packs (frontend/texture_pack.hpp): guest memory as the host sees it (nullptr unless all `length`
    // bytes are mapped), and the palette as the loads left it, with the bytes the last load wrote and the most any
    // load wrote.
    [[nodiscard]] const std::uint8_t *guest_bytes(std::uint32_t address, std::uint32_t length) const noexcept {
        return host(address, length);
    }
    [[nodiscard]] const std::uint8_t *clut_bytes() const noexcept { return reinterpret_cast<const std::uint8_t *>(clut_.data()); }
    [[nodiscard]] std::uint32_t clut_last_bytes() const noexcept { return clut_last_bytes_; }
    [[nodiscard]] std::uint32_t clut_max_bytes() const noexcept { return clut_max_bytes_; }
    // Incremented whenever the palette is reloaded.
    [[nodiscard]] std::uint64_t clut_generation() const noexcept { return clut_generation_; }
    // The colour (ABGR8888) entry `index` of the palette gives, as the current CLUT format reads it.
    [[nodiscard]] std::uint32_t clut_lookup(std::uint32_t index) const;
    // The current camera, for backends that place vertices again (frame interpolation).
    [[nodiscard]] const Matrix43 &world_matrix() const noexcept { return world_; }
    [[nodiscard]] const Matrix43 &view_matrix() const noexcept { return view_; }
    // Incremented whenever the view or projection matrix, the viewport or the screen offset is written.
    [[nodiscard]] std::uint64_t camera_generation() const noexcept { return camera_generation_; }
    // Incremented whenever any GE register or CLUT changes (O(1) fast-path for hardware backends).
    [[nodiscard]] std::uint64_t state_generation() const noexcept { return state_generation_; }

private:
    ListResult run_commands(std::uint32_t pc, std::uint32_t stall, const ListEvent &on_event);
    void execute(std::uint32_t word, std::uint32_t pc);
    void draw_primitive(std::uint32_t data);
    void draw_bezier_or_spline(std::uint32_t cmd, std::uint32_t data);
    void block_transfer(std::uint32_t data);
    void load_clut(std::uint32_t data);

    // Vertex pipeline.
    struct VertexLayout {
        unsigned weight_offset{}, tc_offset{}, color_offset{}, normal_offset{}, pos_offset{}, size{};
    };
    struct DecodedVertex {
        float pos[3]{}, uv[2]{}, color[4]{255, 255, 255, 255}, normal[3]{}, weights[8]{};
        bool has_color{};
        bool has_normal{};
    };
    [[nodiscard]] DecodedVertex decode_vertex(std::uint32_t address, const VertexLayout &layout,
                                              const std::uint8_t *pre_resolved = nullptr) const;
    [[nodiscard]] Vertex transform(const DecodedVertex &in, bool need_clip = true) const;
    [[nodiscard]] Vertex project_clip(const Vertex &v) const;
    void light(const float world_pos[3], const float world_normal[3], Vertex &out, const DecodedVertex &in) const;
    // Lighting's values that do not change within a draw (registers are only written between draws), worked out once
    // by draw_primitive instead of once per vertex: the same operations in the same order, so the colours are the same.
    struct LightSetup {
        float ambient[4]{}, diffuse[4]{}, specular[4]{}, emissive[4]{}, global[4]{};
        std::uint32_t update{};
        bool reverse_normal{}, separate{};
        float shininess{};
        struct Light {
            bool on{};
            unsigned kind{}, comp{};
            float lp[3]{}, ld[3]{}, att[3]{}, cutoff{}, spot_exp{};
            float lac[4]{}, ldc[4]{}, lsc[4]{};
            float direction[3]{}; // a directional light's L, normalized
        } lights[4];
    };
    void prepare_lighting();
    [[nodiscard]] std::uint64_t compute_static_draw_key(std::uint32_t vaddr, std::uint32_t iaddr, std::uint32_t vt,
                                                        unsigned type, unsigned count, unsigned index_format,
                                                        std::uint32_t vsize, std::uint32_t idx_stride,
                                                        const std::uint8_t *vtx_base,
                                                        const std::uint8_t *idx_ptr);
    LightSetup light_setup_;
    bool light_dirty_{true};
    bool light_hash_dirty_{true};
    std::uint64_t light_hash_{0};

    struct ViewportSetup {
        float xscale{}, yscale{}, zscale{};
        float xcenter{}, ycenter{}, zcenter{};
        float offset_x{}, offset_y{};
        float tex_scale_u{1.0f}, tex_scale_v{1.0f};
        float tex_offset_u{}, tex_offset_v{};
        float fog1{}, fog2{};
        float mat_ambient[4]{};
    };
    ViewportSetup vp_setup_{};
    bool vp_dirty_{true};
    std::uint32_t last_vt_{0xFFFFFFFFu};
    VertexLayout last_layout_{};

    // Rasterizer.
    void draw_triangle(const Vertex &a, const Vertex &b, const Vertex &c);
    void draw_triangle_screen(const Vertex &a, const Vertex &b, const Vertex &c);
    void draw_sprite(const Vertex &a, const Vertex &b);
    void draw_line(const Vertex &a, const Vertex &b);
    void draw_point(const Vertex &p);
    [[nodiscard]] Vertex to_screen(const Vertex &clip) const;
    void shade_pixel(int x, int y, float z, float u, float v, const float color[4], const float secondary[3], float fog);

    // Textures.
    void sample_texture(float u, float v, float out[4]) const;
    [[nodiscard]] std::uint32_t fetch_texel(int level, int x, int y) const;

    // Framebuffer access.
    [[nodiscard]] std::uint32_t read_pixel(int x, int y) const;
    void write_pixel(int x, int y, std::uint32_t abgr, std::uint32_t write_mask);


    Backend *backend_{};
    bool backend_list_access_{};
    bool backend_decode_yield_{};
    unsigned backend_decode_vertices_{};
    unsigned backend_decode_max_draw_{};
    unsigned backend_decode_candidates_{};
    unsigned backend_decode_yields_{};
    std::uint64_t backend_unlocked_decode_us_{};
    void begin_backend_list() {
        if (!backend_list_access_) {
            backend_->begin_list_recording();
            backend_list_access_ = true;
        }
    }
    std::uint64_t clut_generation_{};
    std::uint32_t clut_last_bytes_{}, clut_max_bytes_{};
    std::uint64_t camera_generation_{};

    // Direct access to guest RAM and EDRAM for the hot paths (vertices, texels, pixels): no bounds exceptions, an
    // address outside both reads 0 and ignores writes, like the open bus of the real GE would at worst.
    std::uint8_t *ram_{};
    std::uint32_t ram_size_{};
    std::uint8_t *vram_{};
    [[nodiscard]] std::uint8_t *host(std::uint32_t address, std::uint32_t length) const noexcept {
        const std::uint32_t c = address & 0x1FFFFFFFu;
        const std::uint32_t r = c - 0x08000000u;
        if (r < ram_size_ && length <= ram_size_ - r) return ram_ + r;
        const std::uint32_t v = c - 0x04000000u;
        if (v < 0x00800000u) {
            const std::uint32_t o = v & 0x001FFFFFu; // four mirrors of the 2 MiB EDRAM
            if (length <= 0x00200000u - o) return vram_ + o;
        }
        return nullptr;
    }
    [[nodiscard]] std::uint8_t rd8(std::uint32_t a) const noexcept {
        const std::uint8_t *p = host(a, 1);
        return p != nullptr ? *p : 0u;
    }
    [[nodiscard]] std::uint16_t rd16(std::uint32_t a) const noexcept {
        std::uint16_t v = 0;
        if (const std::uint8_t *p = host(a, 2)) std::memcpy(&v, p, 2);
        return v;
    }
    [[nodiscard]] std::uint32_t rd32(std::uint32_t a) const noexcept {
        std::uint32_t v = 0;
        if (const std::uint8_t *p = host(a, 4)) std::memcpy(&v, p, 4);
        return v;
    }
    void wr8(std::uint32_t a, std::uint8_t v) const noexcept {
        if (std::uint8_t *p = host(a, 1)) *p = v;
    }
    void wr16(std::uint32_t a, std::uint16_t v) const noexcept {
        if (std::uint8_t *p = host(a, 2)) std::memcpy(p, &v, 2);
    }
    void wr32(std::uint32_t a, std::uint32_t v) const noexcept {
        if (std::uint8_t *p = host(a, 4)) std::memcpy(p, &v, 4);
    }
    std::array<std::uint32_t, 256> regs_{};
    Matrix43 world_, view_, texgen_;
    std::array<Matrix43, 8> bones_{};
    Matrix44 proj_;
    unsigned world_i_{}, view_i_{}, proj_i_{}, texgen_i_{}, bone_i_{};
    std::array<float, 8> morph_{1, 0, 0, 0, 0, 0, 0, 0};
    std::uint32_t base_{}, offset_{};
    std::uint32_t layers_start_{}, layers_end_{}, layer_{DrawInfo::kNoLayer}; // the list's table of layers (see run)
    std::uint32_t command_address_{};
    static constexpr std::uint32_t kMaxLayers = 256u;
    std::vector<std::uint32_t> call_stack_;
    std::span<const DrawCommandTag> command_tags_;
    std::vector<std::uint64_t> call_tags_;
    std::uint64_t active_draw_tag_{};
    [[nodiscard]] std::uint64_t draw_tag_at(std::uint32_t pc) const;
    std::array<std::uint32_t, 256> clut_{};
    std::vector<Vertex> verts_; // draw_primitive's vertices, kept between draws so that a draw allocates nothing
    std::uint64_t state_generation_{1};
    Stats stats_;
};

// float24 → float (GE "float" parameters carry the top 24 bits of an IEEE single).
[[nodiscard]] float float24(std::uint32_t data);

} // namespace mhf::psp::gpu
