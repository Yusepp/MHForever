#include "ge.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>

#define XXH_INLINE_ALL
#include "xxhash.h"

namespace mhf::psp::gpu {

namespace {

enum : std::uint32_t {
    kNop = 0x00, kVaddr = 0x01, kIaddr = 0x02, kPrim = 0x04, kBezier = 0x05, kSpline = 0x06, kBoundingBox = 0x07,
    kJump = 0x08, kBJump = 0x09, kCall = 0x0A, kRet = 0x0B, kEnd = 0x0C, kSignal = 0x0E, kFinish = 0x0F,
    kBase = 0x10, kVertexType = 0x12, kOffsetAddr = 0x13, kOrigin = 0x14,
    kLightingEnable = 0x17, kLightEnable0 = 0x18, kCullFaceEnable = 0x1D, kTextureMapEnable = 0x1E,
    kFogEnable = 0x1F, kAlphaBlendEnable = 0x21, kAlphaTestEnable = 0x22, kZTestEnable = 0x23,
    kStencilTestEnable = 0x24, kColorTestEnable = 0x27, kLogicOpEnable = 0x28,
    kBoneMatrixNumber = 0x2A, kBoneMatrixData = 0x2B, kMorphWeight0 = 0x2C,
    kWorldMatrixNumber = 0x3A, kWorldMatrixData = 0x3B, kViewMatrixNumber = 0x3C, kViewMatrixData = 0x3D,
    kProjMatrixNumber = 0x3E, kProjMatrixData = 0x3F, kTgenMatrixNumber = 0x40, kTgenMatrixData = 0x41,
    kViewportXScale = 0x42, kViewportYScale = 0x43, kViewportZScale = 0x44,
    kViewportXCenter = 0x45, kViewportYCenter = 0x46, kViewportZCenter = 0x47,
    kTexScaleU = 0x48, kTexScaleV = 0x49, kTexOffsetU = 0x4A, kTexOffsetV = 0x4B, kOffsetX = 0x4C, kOffsetY = 0x4D,
    kShadeMode = 0x50, kReverseNormal = 0x51, kMaterialUpdate = 0x53, kMaterialEmissive = 0x54,
    kMaterialAmbient = 0x55, kMaterialDiffuse = 0x56, kMaterialSpecular = 0x57, kMaterialAlpha = 0x58,
    kMaterialSpecularCoef = 0x5B, kAmbientColor = 0x5C, kAmbientAlpha = 0x5D, kLightMode = 0x5E,
    kLightType0 = 0x5F, kLightPos0 = 0x63, kLightDir0 = 0x6F, kLightAtt0 = 0x7B, kLightSpotExp0 = 0x87,
    kLightSpotCutoff0 = 0x8B, kLightColor0 = 0x8F,
    kCull = 0x9B, kFramebufPtr = 0x9C, kFramebufWidth = 0x9D, kZbufPtr = 0x9E, kZbufWidth = 0x9F,
    kTexAddr0 = 0xA0, kTexBufWidth0 = 0xA8, kClutAddr = 0xB0, kClutAddrUpper = 0xB1,
    kTransferSrc = 0xB2, kTransferSrcW = 0xB3, kTransferDst = 0xB4, kTransferDstW = 0xB5, kTexSize0 = 0xB8,
    kTexMapMode = 0xC0, kTexShadeLs = 0xC1, kTexMode = 0xC2, kTexFormat = 0xC3, kLoadClut = 0xC4,
    kClutFormat = 0xC5, kTexFilter = 0xC6, kTexWrap = 0xC7, kTexFunc = 0xC9, kTexEnvColor = 0xCA,
    kFog1 = 0xCD, kFog2 = 0xCE, kFogColor = 0xCF, kFramebufPixFormat = 0xD2, kClearMode = 0xD3,
    kScissor1 = 0xD4, kScissor2 = 0xD5, kMinZ = 0xD6, kMaxZ = 0xD7, kColorTest = 0xD8, kColorRef = 0xD9,
    kColorTestMask = 0xDA, kAlphaTest = 0xDB, kStencilTest = 0xDC, kStencilOp = 0xDD, kZTest = 0xDE,
    kBlendMode = 0xDF, kBlendFixedA = 0xE0, kBlendFixedB = 0xE1, kLogicOp = 0xE6, kZWriteDisable = 0xE7,
    kMaskRgb = 0xE8, kMaskAlpha = 0xE9, kTransferStart = 0xEA, kTransferSrcPos = 0xEB, kTransferDstPos = 0xEC,
    kTransferSize = 0xEE,
};

constexpr std::uint32_t kVram = 0x04000000u;

std::uint32_t pack(float r, float g, float b, float a) {
    auto c = [](float v) { return static_cast<std::uint32_t>(std::clamp(v, 0.0f, 255.0f) + 0.5f) & 0xFFu; };
    return c(r) | (c(g) << 8u) | (c(b) << 16u) | (c(a) << 24u);
}

void unpack(std::uint32_t abgr, float out[4]) {
    out[0] = static_cast<float>(abgr & 0xFFu);
    out[1] = static_cast<float>((abgr >> 8u) & 0xFFu);
    out[2] = static_cast<float>((abgr >> 16u) & 0xFFu);
    out[3] = static_cast<float>(abgr >> 24u);
}

std::uint32_t expand5(std::uint32_t v) { return (v << 3u) | (v >> 2u); }
std::uint32_t expand6(std::uint32_t v) { return (v << 2u) | (v >> 4u); }
std::uint32_t expand4(std::uint32_t v) { return v | (v << 4u); }

// 16-bit color in one of the PSP formats → ABGR8888.
std::uint32_t decode16(std::uint32_t p, std::uint32_t format) {
    switch (format) {
    case 0: return expand5(p & 31u) | (expand6((p >> 5u) & 63u) << 8u) | (expand5((p >> 11u) & 31u) << 16u) | 0xFF000000u;
    case 1: return expand5(p & 31u) | (expand5((p >> 5u) & 31u) << 8u) | (expand5((p >> 10u) & 31u) << 16u) |
                   ((p & 0x8000u) != 0 ? 0xFF000000u : 0u);
    default: return expand4(p & 15u) | (expand4((p >> 4u) & 15u) << 8u) | (expand4((p >> 8u) & 15u) << 16u) |
                    (expand4((p >> 12u) & 15u) << 24u);
    }
}

std::uint32_t encode16(std::uint32_t c, std::uint32_t format) {
    const std::uint32_t r = c & 0xFFu, g = (c >> 8u) & 0xFFu, b = (c >> 16u) & 0xFFu, a = c >> 24u;
    switch (format) {
    case 0: return (r >> 3u) | ((g >> 2u) << 5u) | ((b >> 3u) << 11u);
    case 1: return (r >> 3u) | ((g >> 3u) << 5u) | ((b >> 3u) << 10u) | ((a >= 0x80u) ? 0x8000u : 0u);
    default: return (r >> 4u) | ((g >> 4u) << 4u) | ((b >> 4u) << 8u) | ((a >> 4u) << 12u);
    }
}

void mul44(const Matrix44 &m, const float in[4], float out[4]) {
    for (int i = 0; i < 4; ++i) {
        out[i] = in[0] * m.m[static_cast<std::size_t>(i)] + in[1] * m.m[static_cast<std::size_t>(4 + i)] +
                 in[2] * m.m[static_cast<std::size_t>(8 + i)] + in[3] * m.m[static_cast<std::size_t>(12 + i)];
    }
}

bool compare(std::uint32_t func, int value, int ref) {
    switch (func & 7u) {
    case 0: return false;
    case 1: return true;
    case 2: return value == ref;
    case 3: return value != ref;
    case 4: return value < ref;
    case 5: return value <= ref;
    case 6: return value > ref;
    default: return value >= ref;
    }
}

Vertex lerp(const Vertex &a, const Vertex &b, float t) {
    auto l = [t](float x, float y) { return x + (y - x) * t; };
    Vertex v;
    v.x = l(a.x, b.x); v.y = l(a.y, b.y); v.z = l(a.z, b.z); v.w = l(a.w, b.w);
    v.u = l(a.u, b.u); v.v = l(a.v, b.v);
    v.r = l(a.r, b.r); v.g = l(a.g, b.g); v.b = l(a.b, b.b); v.a = l(a.a, b.a);
    v.sr = l(a.sr, b.sr); v.sg = l(a.sg, b.sg); v.sb = l(a.sb, b.sb);
    v.fog = l(a.fog, b.fog);
    for (int i = 0; i < 3; ++i) v.world[i] = l(a.world[i], b.world[i]);
    v.has_world = a.has_world && b.has_world;
    for (int i = 0; i < 3; ++i) v.normal[i] = l(a.normal[i], b.normal[i]);
    v.has_normal = a.has_normal && b.has_normal;
    return v;
}

} // namespace

float float24(std::uint32_t data) { return std::bit_cast<float>(data << 8u); }

Ge::Ge(psprecomp::GuestMemory &memory) {
    ram_size_ = memory.size();
    ram_ = memory.raw_pointer(psprecomp::GuestMemory::kPhysicalBase, ram_size_);
    vram_ = memory.raw_pointer(psprecomp::GuestMemory::kVramPhysicalBase, psprecomp::GuestMemory::kVramSize);
}

// ---------------------------------------------------------------- display lists

Ge::ListResult Ge::run(std::uint32_t pc, std::uint32_t stall, const ListEvent &on_event,
                       std::span<const DrawCommandTag> tags) {
    static const bool detail = std::getenv("MHF_GE_TIMING") != nullptr;
    struct EndBackendList {
        Ge &ge;
        std::uint32_t address;
        std::chrono::steady_clock::time_point started;
        std::uint64_t transform_start, assemble_start;

        ~EndBackendList() {
            if (ge.backend_list_access_) {
                ge.backend_->end_list_recording();
                ge.backend_list_access_ = false;
            }
            if (started != std::chrono::steady_clock::time_point{}) {
                const auto elapsed = std::chrono::steady_clock::now() - started;
                if (elapsed >= std::chrono::milliseconds(8)) {
                    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
                    std::fprintf(stderr, "[ge][slow-list] list=%08x elapsed_us=%lld vertices_us=%llu drawing_us=%llu\n",
                                 address, static_cast<long long>(us),
                                 static_cast<unsigned long long>((ge.stats_.transform_ns - transform_start) / 1000u),
                                 static_cast<unsigned long long>((ge.stats_.assemble_ns - assemble_start) / 1000u));
                }
            }
            static const bool print = [] {
                const char *v = std::getenv("MHF_PACE_TRACE");
                return v && v[0] == '2';
            }();
            if (print && ge.backend_decode_max_draw_ != 0) {
                std::fprintf(stderr, "[ge][unlocked-decode] list=%08x max_draw=%u candidates=%u draws=%u decode_us=%llu\n",
                             address, ge.backend_decode_max_draw_, ge.backend_decode_candidates_,
                             ge.backend_decode_yields_, static_cast<unsigned long long>(ge.backend_unlocked_decode_us_));
            }
        }
    } backend_list{*this, pc, detail ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{},
                   detail ? stats_.transform_ns : 0u, detail ? stats_.assemble_ns : 0u};
    // Let the native render worker take the backend between draws.
    backend_decode_yield_ = backend_ != nullptr;
    backend_decode_vertices_ = 0;
    backend_decode_max_draw_ = 0;
    backend_decode_candidates_ = 0;
    backend_decode_yields_ = 0;
    backend_unlocked_decode_us_ = 0;
    command_tags_ = tags;
    // A list that starts with a table of layers (how Monster Hunter sorts its 2D, DrawInfo::layer): entries of two
    // words, a BASE and the JUMP to what the layer holds, which jumps back to the next entry. The game keeps two such
    // lists, one per flip, and what a layer holds may lie right after the table, so the table is measured: it lasts as
    // long as the words are a BASE and a JUMP.
    layers_start_ = pc & 0x0FFFFFFFu;
    layers_end_ = layers_start_;
    while (layers_end_ - layers_start_ < kMaxLayers * 8u && (rd32(layers_end_) >> 24u) == kBase &&
           (rd32(layers_end_ + 4u) >> 24u) == kJump) {
        layers_end_ += 8u;
    }
    layer_ = DrawInfo::kNoLayer;
    const ListResult result = run_commands(pc, stall, on_event);
    command_tags_ = {};
    if (backend_ != nullptr) {
        begin_backend_list();
        backend_->flush();
    }
    return result;
}

std::uint64_t Ge::draw_tag_at(std::uint32_t pc) const {
    pc &= 0x0FFFFFFFu;
    const auto it = std::upper_bound(command_tags_.begin(), command_tags_.end(), pc,
        [](std::uint32_t address, const DrawCommandTag &tag) { return address < tag.begin; });
    if (it != command_tags_.begin() && pc < (it - 1)->end) return (it - 1)->tag;
    return call_tags_.empty() ? 0u : call_tags_.back();
}

Ge::ListResult Ge::run_commands(std::uint32_t pc, std::uint32_t stall, const ListEvent &on_event) {
    constexpr std::uint64_t kMaxCommands = 20'000'000u;
    for (std::uint64_t n = 0; n < kMaxCommands; ++n) {
        if (stall != 0 && (pc & 0x0FFFFFFFu) == (stall & 0x0FFFFFFFu)) {
            return {pc, false, true};
        }
        const std::uint32_t word = rd32(pc);
        const std::uint32_t cmd = word >> 24u;
        const std::uint32_t data = word & 0x00FFFFFFu;
        const std::uint32_t here = pc;
        pc += 4u;
        ++stats_.commands;
        auto relative = [&](std::uint32_t d) { return (offset_ + (((base_ & 0x000F0000u) << 8u) | d)) & 0x0FFFFFFFu; };
        switch (cmd) {
        case kJump: {
            // The JUMP of an entry of the list's table of layers: what follows is in that layer.
            const std::uint32_t masked_here = here & 0x0FFFFFFFu;
            if (masked_here >= layers_start_ && masked_here < layers_end_ &&
                ((masked_here - layers_start_) & 7u) == 4u) {
                layer_ = (masked_here - layers_start_) / 8u;
            }
            pc = relative(data & 0x00FFFFFCu);
            continue;
        }
        case kBJump: continue; // taken only when the last bounding box was invisible; we draw everything
        case kCall:
            if (call_stack_.size() < 128u) { // cap at 64 nested calls to guard cyclic lists
                call_stack_.push_back(pc);
                call_stack_.push_back(offset_);
                call_tags_.push_back(command_tags_.empty() ? 0u : draw_tag_at(here));
                pc = relative(data & 0x00FFFFFCu);
            }
            continue;
        case kRet:
            if (call_stack_.size() >= 2) {
                offset_ = call_stack_.back();
                call_stack_.pop_back();
                if (!call_tags_.empty()) call_tags_.pop_back();
                pc = call_stack_.back();
                call_stack_.pop_back();
            }
            continue;
        case kSignal: {
            const std::uint32_t next = rd32(pc);
            if ((next >> 24u) == kEnd) pc += 4u; // SIGNAL is paired with the END that follows it
            if (on_event) on_event(false, data & 0xFFFFu);
            continue;
        }
        case kFinish:
            if (on_event) on_event(true, data & 0xFFFFu);
            continue;
        case kEnd:
            call_stack_.clear();
            call_tags_.clear();
            return {pc, true, false};
        case kBase: base_ = data; regs_[cmd] = data; continue;
        case kOffsetAddr: offset_ = data << 8u; continue;
        case kOrigin: offset_ = here & 0x0FFFFFFFu; continue;
        case kVaddr: regs_[cmd] = relative(data); continue;
        case kIaddr: regs_[cmd] = relative(data); continue;
        default: execute(word, here); continue;
        }
    }
    std::fprintf(stderr, "[ge] display list did not end within the command limit at %08X\n", pc);
    call_stack_.clear();
    call_tags_.clear();
    return {pc, true, false};
}

void Ge::execute(std::uint32_t word, std::uint32_t pc) {
    const std::uint32_t cmd = word >> 24u;
    const std::uint32_t data = word & 0x00FFFFFFu;
    switch (cmd) {
    case kPrim:
        command_address_ = pc;
        active_draw_tag_ = draw_tag_at(pc);
        regs_[cmd] = data;
        draw_primitive(data);
        return;
    case kBezier: case kSpline:
        command_address_ = pc;
        active_draw_tag_ = draw_tag_at(pc);
        draw_bezier_or_spline(cmd, data);
        return;
    case kBoundingBox: return;
    case kWorldMatrixNumber: world_i_ = data & 15u; return;
    case kWorldMatrixData: if (world_i_ < 12) world_.m[world_i_++] = float24(data); return;
    case kViewMatrixNumber: view_i_ = data & 15u; return;
    case kViewMatrixData: if (view_i_ < 12) view_.m[view_i_++] = float24(data); ++camera_generation_; return;
    case kProjMatrixNumber: proj_i_ = data & 15u; return;
    case kProjMatrixData: if (proj_i_ < 16) proj_.m[proj_i_++] = float24(data); ++camera_generation_; return;
    case kTgenMatrixNumber: texgen_i_ = data & 15u; return;
    case kTgenMatrixData: if (texgen_i_ < 12) texgen_.m[texgen_i_++] = float24(data); return;
    case kBoneMatrixNumber: bone_i_ = data & 0x7Fu; return;
    case kBoneMatrixData:
        if (bone_i_ < 96) {
            bones_[bone_i_ / 12u].m[bone_i_ % 12u] = float24(data);
            ++bone_i_;
        }
        return;
    case kLoadClut: load_clut(data); return;
    case kTransferStart: block_transfer(data); return;
    case 0xCBu: // TFLUSH: guest flushed texture cache after updating texture RAM/VRAM
        regs_[cmd] = data;
        ++state_generation_;
        return;
    default:
        if (cmd >= kMorphWeight0 && cmd < kMorphWeight0 + 8) morph_[cmd - kMorphWeight0] = float24(data);
        if ((cmd >= kViewportXScale && cmd <= kViewportZCenter) || cmd == kOffsetX || cmd == kOffsetY) ++camera_generation_;
        if (regs_[cmd] != data) {
            regs_[cmd] = data;
            ++state_generation_;
            if ((cmd >= kViewportXScale && cmd <= kOffsetY) || cmd == kFog1 || cmd == kFog2 ||
                cmd == kMaterialAmbient || cmd == kMaterialAlpha) {
                vp_dirty_ = true;
            }
            if ((cmd >= kLightingEnable && cmd <= kLightEnable0 + 3u) ||
                (cmd >= kReverseNormal && cmd < kLightColor0 + 12u)) {
                light_dirty_ = true;
                light_hash_dirty_ = true;
            }
        }
        return;
    }
}

// ---------------------------------------------------------------- vertex decoding

namespace {
unsigned type_size(unsigned format, unsigned base) { return format == 0 ? 0 : (format == 3 ? 4u : format) * base; }
unsigned align_of(unsigned format) { return format == 3 ? 4u : format; }

template <typename Layout>
Layout layout_for(std::uint32_t vt) {
    const unsigned tc = vt & 3u, color = (vt >> 2u) & 7u, normal = (vt >> 5u) & 3u, pos = (vt >> 7u) & 3u;
    const unsigned weight = (vt >> 9u) & 3u, weights = ((vt >> 14u) & 7u) + 1u;
    Layout l;
    unsigned offset = 0, biggest = 1;
    auto place = [&](unsigned bytes, unsigned alignment) {
        offset = (offset + alignment - 1u) & ~(alignment - 1u);
        const unsigned at = offset;
        offset += bytes;
        biggest = std::max(biggest, alignment);
        return at;
    };
    if (weight != 0) l.weight_offset = place(type_size(weight, 1) * weights, align_of(weight));
    if (tc != 0) l.tc_offset = place(type_size(tc, 1) * 2u, align_of(tc));
    if (color != 0) {
        const unsigned bytes = color == 7 ? 4u : 2u;
        l.color_offset = place(bytes, bytes);
    }
    if (normal != 0) l.normal_offset = place(type_size(normal, 1) * 3u, align_of(normal));
    l.pos_offset = place(type_size(pos != 0 ? pos : 3u, 1) * 3u, align_of(pos != 0 ? pos : 3u));
    l.size = (offset + biggest - 1u) & ~(biggest - 1u);
    return l;
}
} // namespace

Ge::DecodedVertex Ge::decode_vertex(std::uint32_t address, const VertexLayout &l,
                                    const std::uint8_t *pre_resolved) const {
    const std::uint32_t vt = regs_[kVertexType];
    const bool through = (vt & (1u << 23u)) != 0;
    const unsigned tc = vt & 3u, color = (vt >> 2u) & 7u, normal = (vt >> 5u) & 3u, pos = (vt >> 7u) & 3u;
    const unsigned weight = (vt >> 9u) & 3u, weights = ((vt >> 14u) & 7u) + 1u;
    const unsigned morphs = ((vt >> 18u) & 7u) + 1u;
    // Use the draw-hoisted pointer for non-indexed draws, else resolve once for the vertex (+ morph targets).
    const std::uint8_t *const base_ptr = pre_resolved != nullptr ? pre_resolved : host(address, l.size * morphs);
    DecodedVertex out{};
    if (morphs == 1u && base_ptr != nullptr) {
        auto r16 = [](const std::uint8_t *p) noexcept {
            std::uint16_t v;
            std::memcpy(&v, p, 2);
            return v;
        };
        auto r32 = [](const std::uint8_t *p) noexcept {
            std::uint32_t v;
            std::memcpy(&v, p, 4);
            return v;
        };
        if (weight != 0) {
            const std::uint8_t *p = base_ptr + l.weight_offset;
            const unsigned n = std::min(weights, 8u);
            if (weight == 1) {
                for (unsigned i = 0; i < n; ++i) out.weights[i] = static_cast<float>(p[i]) * (1.0f / 128.0f);
            } else if (weight == 2) {
                for (unsigned i = 0; i < n; ++i) out.weights[i] = static_cast<float>(r16(p + i * 2u)) * (1.0f / 32768.0f);
            } else {
                for (unsigned i = 0; i < n; ++i) out.weights[i] = std::bit_cast<float>(r32(p + i * 4u));
            }
        }
        if (tc != 0) {
            const std::uint8_t *p = base_ptr + l.tc_offset;
            if (tc == 1) {
                const float scale = through ? 1.0f : (1.0f / 128.0f);
                out.uv[0] = static_cast<float>(p[0]) * scale;
                out.uv[1] = static_cast<float>(p[1]) * scale;
            } else if (tc == 2) {
                const float scale = through ? 1.0f : (1.0f / 32768.0f);
                out.uv[0] = static_cast<float>(r16(p)) * scale;
                out.uv[1] = static_cast<float>(r16(p + 2u)) * scale;
            } else {
                out.uv[0] = std::bit_cast<float>(r32(p));
                out.uv[1] = std::bit_cast<float>(r32(p + 4u));
            }
        }
        if (color != 0) {
            const std::uint8_t *p = base_ptr + l.color_offset;
            if (color == 7) unpack(r32(p), out.color);
            else unpack(decode16(r16(p), color - 4u), out.color);
            out.has_color = true;
        }
        if (normal != 0) {
            const std::uint8_t *p = base_ptr + l.normal_offset;
            if (normal == 1) {
                for (unsigned i = 0; i < 3; ++i) out.normal[i] = static_cast<float>(static_cast<std::int8_t>(p[i])) * (1.0f / 128.0f);
            } else if (normal == 2) {
                for (unsigned i = 0; i < 3; ++i) out.normal[i] = static_cast<float>(static_cast<std::int16_t>(r16(p + i * 2u))) * (1.0f / 32768.0f);
            } else {
                for (unsigned i = 0; i < 3; ++i) out.normal[i] = std::bit_cast<float>(r32(p + i * 4u));
            }
            out.has_normal = true;
        }
        const unsigned pf = pos != 0 ? pos : 3u;
        const std::uint8_t *p = base_ptr + l.pos_offset;
        if (pf == 1) {
            const float scale = through ? 1.0f : (1.0f / 128.0f);
            for (unsigned i = 0; i < 3; ++i) out.pos[i] = static_cast<float>(static_cast<std::int8_t>(p[i])) * scale;
        } else if (pf == 2) {
            if (through) {
                out.pos[0] = static_cast<float>(static_cast<std::int16_t>(r16(p)));
                out.pos[1] = static_cast<float>(static_cast<std::int16_t>(r16(p + 2u)));
                out.pos[2] = static_cast<float>(r16(p + 4u));
            } else {
                for (unsigned i = 0; i < 3; ++i) out.pos[i] = static_cast<float>(static_cast<std::int16_t>(r16(p + i * 2u))) * (1.0f / 32768.0f);
            }
        } else {
            for (unsigned i = 0; i < 3; ++i) out.pos[i] = std::bit_cast<float>(r32(p + i * 4u));
        }
        return out;
    }
    auto read_u8 = [&](std::uint32_t off) -> std::uint8_t {
        return base_ptr != nullptr ? base_ptr[off] : rd8(address + off);
    };
    auto read_u16 = [&](std::uint32_t off) -> std::uint16_t {
        if (base_ptr != nullptr) {
            std::uint16_t v = 0;
            std::memcpy(&v, base_ptr + off, 2);
            return v;
        }
        return rd16(address + off);
    };
    auto read_u32 = [&](std::uint32_t off) -> std::uint32_t {
        if (base_ptr != nullptr) {
            std::uint32_t v = 0;
            std::memcpy(&v, base_ptr + off, 4);
            return v;
        }
        return rd32(address + off);
    };
    auto s8 = [&](std::uint32_t off) { return static_cast<float>(static_cast<std::int8_t>(read_u8(off))); };
    auto u8 = [&](std::uint32_t off) { return static_cast<float>(read_u8(off)); };
    auto s16 = [&](std::uint32_t off) { return static_cast<float>(static_cast<std::int16_t>(read_u16(off))); };
    auto u16 = [&](std::uint32_t off) { return static_cast<float>(read_u16(off)); };
    auto f32 = [&](std::uint32_t off) { return std::bit_cast<float>(read_u32(off)); };

    for (unsigned m = 0; m < morphs; ++m) {
        const std::uint32_t v = m * l.size;
        const float mw = morphs > 1 ? morph_[m] : 1.0f;
        if (weight != 0) {
            const unsigned w_step = type_size(weight, 1);
            for (unsigned i = 0; i < weights && i < 8; ++i) {
                const std::uint32_t off = v + l.weight_offset + i * w_step;
                out.weights[i] += mw * (weight == 1 ? u8(off) / 128.0f : weight == 2 ? u16(off) / 32768.0f : f32(off));
            }
        }
        if (tc != 0) {
            const unsigned tc_step = type_size(tc, 1);
            for (unsigned i = 0; i < 2; ++i) {
                const std::uint32_t off = v + l.tc_offset + i * tc_step;
                float t = tc == 1 ? u8(off) : tc == 2 ? u16(off) : f32(off);
                if (!through) t = tc == 1 ? t / 128.0f : tc == 2 ? t / 32768.0f : t;
                out.uv[i] += mw * t;
            }
        }
        if (color != 0) {
            float c[4];
            const std::uint32_t off = v + l.color_offset;
            if (color == 7) unpack(read_u32(off), c);
            else unpack(decode16(read_u16(off), color - 4u), c);
            for (int i = 0; i < 4; ++i) out.color[i] = (m == 0 ? 0.0f : out.color[i]) + mw * c[i];
            out.has_color = true;
        }
        if (normal != 0) {
            const unsigned n_step = type_size(normal, 1);
            for (unsigned i = 0; i < 3; ++i) {
                const std::uint32_t off = v + l.normal_offset + i * n_step;
                out.normal[i] += mw * (normal == 1 ? s8(off) / 128.0f : normal == 2 ? s16(off) / 32768.0f : f32(off));
            }
            out.has_normal = true;
        }
        const unsigned pf = pos != 0 ? pos : 3u;
        const unsigned p_step = type_size(pf, 1);
        for (unsigned i = 0; i < 3; ++i) {
            const std::uint32_t off = v + l.pos_offset + i * p_step;
            float p;
            if (through) {
                p = pf == 1 ? s8(off) : pf == 2 ? (i == 2 ? u16(off) : s16(off)) : f32(off);
            } else {
                p = pf == 1 ? s8(off) / 128.0f : pf == 2 ? s16(off) / 32768.0f : f32(off);
            }
            out.pos[i] += mw * p;
        }
    }
    return out;
}

// ---------------------------------------------------------------- transform and lighting

void Ge::prepare_lighting() {
    LightSetup &s = light_setup_;
    unpack(regs_[kMaterialAmbient] | (regs_[kMaterialAlpha] << 24u), s.ambient);
    unpack(regs_[kMaterialDiffuse], s.diffuse);
    unpack(regs_[kMaterialSpecular], s.specular);
    unpack(regs_[kMaterialEmissive], s.emissive);
    unpack(regs_[kAmbientColor] | (regs_[kAmbientAlpha] << 24u), s.global);
    s.update = regs_[kMaterialUpdate];
    s.reverse_normal = (regs_[kReverseNormal] & 1u) != 0;
    s.shininess = float24(regs_[kMaterialSpecularCoef]);
    s.separate = (regs_[kLightMode] & 1u) != 0;
    for (unsigned i = 0; i < 4; ++i) {
        LightSetup::Light &l = s.lights[i];
        l.on = (regs_[kLightEnable0 + i] & 1u) != 0;
        if (!l.on) continue;
        const std::uint32_t type = regs_[kLightType0 + i];
        l.kind = (type >> 8u) & 3u; // 0 directional, 1 point, 2 spot
        l.comp = type & 3u;         // 0 diffuse, 1 diffuse+specular, 2 powered diffuse
        for (unsigned c = 0; c < 3; ++c) {
            l.lp[c] = float24(regs_[kLightPos0 + i * 3 + c]);
            l.ld[c] = float24(regs_[kLightDir0 + i * 3 + c]);
            l.att[c] = float24(regs_[kLightAtt0 + i * 3 + c]);
        }
        l.cutoff = float24(regs_[kLightSpotCutoff0 + i]);
        l.spot_exp = float24(regs_[kLightSpotExp0 + i]);
        unpack(regs_[kLightColor0 + i * 3 + 0], l.lac);
        unpack(regs_[kLightColor0 + i * 3 + 1], l.ldc);
        unpack(regs_[kLightColor0 + i * 3 + 2], l.lsc);
        std::copy(l.lp, l.lp + 3, l.direction);
        const float ll = std::sqrt(l.direction[0] * l.direction[0] + l.direction[1] * l.direction[1] + l.direction[2] * l.direction[2]);
        if (ll > 0) for (float &c : l.direction) c /= ll;
        if (l.kind == 2) {
            const float dl = std::sqrt(l.ld[0] * l.ld[0] + l.ld[1] * l.ld[1] + l.ld[2] * l.ld[2]);
            if (dl > 0) for (float &c : l.ld) c /= dl;
            else l.ld[0] = l.ld[1] = l.ld[2] = 0.0f;
        }
    }
}

void Ge::light(const float wp[3], const float wn[3], Vertex &out, const DecodedVertex &in) const {
    const LightSetup &s = light_setup_;
    float vc[4] = {in.color[0], in.color[1], in.color[2], in.color[3]};
    const std::uint32_t update = in.has_color ? s.update : 0u;
    float ambient[4], diffuse[4], specular[4];
    std::copy(s.ambient, s.ambient + 4, ambient);
    std::copy(s.diffuse, s.diffuse + 4, diffuse);
    std::copy(s.specular, s.specular + 4, specular);
    const float *emissive = s.emissive, *global = s.global;
    if ((update & 1u) != 0) std::copy(vc, vc + 4, ambient);
    if ((update & 2u) != 0) std::copy(vc, vc + 4, diffuse);
    if ((update & 4u) != 0) std::copy(vc, vc + 4, specular);

    float r = emissive[0] + global[0] * ambient[0] / 255.0f;
    float g = emissive[1] + global[1] * ambient[1] / 255.0f;
    float b = emissive[2] + global[2] * ambient[2] / 255.0f;
    float sr = 0, sg = 0, sb = 0;
    const float a = global[3] * ambient[3] / 255.0f;
    float n[3] = {wn[0], wn[1], wn[2]};
    if (!out.has_normal) {
        const float nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (nl > 0) for (float &c : n) c /= nl;
    }
    if (s.reverse_normal) for (float &c : n) c = -c;
    const float shininess = s.shininess;

    for (unsigned i = 0; i < 4; ++i) {
        const LightSetup::Light &l = s.lights[i];
        if (!l.on) continue;
        float L[3];
        float attenuation = 1.0f;
        if (l.kind == 0) {
            std::copy(l.direction, l.direction + 3, L);
        } else {
            for (unsigned c = 0; c < 3; ++c) L[c] = l.lp[c] - wp[c];
            const float d = std::sqrt(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]);
            const float denom = l.att[0] + l.att[1] * d + l.att[2] * d * d;
            attenuation = denom > 0 ? std::min(1.0f, 1.0f / denom) : 1.0f;
            if (d > 0) {
                const float inv_d = 1.0f / d;
                L[0] *= inv_d; L[1] *= inv_d; L[2] *= inv_d;
            }
        }
        if (l.kind == 2) {
            const float *ld = l.ld;
            float spot = -(L[0] * ld[0] + L[1] * ld[1] + L[2] * ld[2]);
            spot = spot >= l.cutoff ? std::pow(std::max(spot, 0.0f), l.spot_exp) : 0.0f;
            attenuation *= spot;
        }
        const float *lac = l.lac, *ldc = l.ldc, *lsc = l.lsc;
        float dot = std::max(0.0f, n[0] * L[0] + n[1] * L[1] + n[2] * L[2]);
        if (l.comp == 2) dot = std::pow(dot, shininess);
        r += attenuation * (lac[0] * ambient[0] + ldc[0] * diffuse[0] * dot) / 255.0f;
        g += attenuation * (lac[1] * ambient[1] + ldc[1] * diffuse[1] * dot) / 255.0f;
        b += attenuation * (lac[2] * ambient[2] + ldc[2] * diffuse[2] * dot) / 255.0f;
        if (l.comp == 1 && dot > 0) {
            float h[3] = {L[0], L[1], L[2] + 1.0f};
            const float hl = std::sqrt(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]);
            const float sp = hl > 0 ? std::pow(std::max(0.0f, (n[0] * h[0] + n[1] * h[1] + n[2] * h[2]) / hl), shininess)
                                    : 0.0f;
            sr += attenuation * lsc[0] * specular[0] * sp / 255.0f;
            sg += attenuation * lsc[1] * specular[1] * sp / 255.0f;
            sb += attenuation * lsc[2] * specular[2] * sp / 255.0f;
        }
    }
    if (!s.separate) {
        r += sr; g += sg; b += sb;
        sr = sg = sb = 0;
    }
    out.r = std::min(r, 255.0f);
    out.g = std::min(g, 255.0f);
    out.b = std::min(b, 255.0f);
    out.a = std::min(a, 255.0f);
    out.sr = std::min(sr, 255.0f);
    out.sg = std::min(sg, 255.0f);
    out.sb = std::min(sb, 255.0f);
}

Vertex Ge::transform(const DecodedVertex &in, bool need_clip) const {
    const std::uint32_t vt = regs_[kVertexType];
    Vertex out;
    const bool through = (vt & (1u << 23u)) != 0;
    if (through) {
        out.x = in.pos[0];
        out.y = in.pos[1];
        out.z = in.pos[2];
        out.w = 1.0f;
        out.u = in.uv[0];
        out.v = in.uv[1];
        if (in.has_color) {
            out.r = in.color[0]; out.g = in.color[1]; out.b = in.color[2]; out.a = in.color[3];
        } else {
            out.r = vp_setup_.mat_ambient[0];
            out.g = vp_setup_.mat_ambient[1];
            out.b = vp_setup_.mat_ambient[2];
            out.a = vp_setup_.mat_ambient[3];
        }
        return out;
    }
    const bool lighting_on = (regs_[kLightingEnable] & 1u) != 0;
    const bool need_normal = in.has_normal;
    std::copy(in.pos, in.pos + 3, out.bind_pos);
    if (need_normal) std::copy(in.normal, in.normal + 3, out.bind_normal);
    // Skinning.
    float model[3] = {in.pos[0], in.pos[1], in.pos[2]};
    float normal[3] = {in.normal[0], in.normal[1], in.normal[2]};
    if (((vt >> 9u) & 3u) != 0) {
        const unsigned count = ((vt >> 14u) & 7u) + 1u;
        out.weight_count = static_cast<std::uint8_t>(count);
        std::copy(in.weights, in.weights + count, out.weights);
        float p[3] = {0, 0, 0}, nn[3] = {0, 0, 0};
        for (unsigned i = 0; i < count; ++i) {
            const float w = in.weights[i];
            if (w == 0.0f) continue;
            float tp[3];
            mul43(bones_[i], in.pos, tp);
            p[0] += tp[0] * w; p[1] += tp[1] * w; p[2] += tp[2] * w;
            if (need_normal) {
                float tn[3];
                mul43(bones_[i], in.normal, tn, 0.0f);
                nn[0] += tn[0] * w; nn[1] += tn[1] * w; nn[2] += tn[2] * w;
            }
        }
        std::copy(p, p + 3, model);
        if (need_normal) std::copy(nn, nn + 3, normal);
    }
    float world[3], wn[3] = {0.0f, 0.0f, 0.0f};
    mul43(world_, model, world);
    if (need_normal || lighting_on) mul43(world_, normal, wn, 0.0f);
    if (need_normal) {
        const float nlen = std::sqrt(wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2]);
        if (nlen > 1e-6f) {
            const float inv = 1.0f / nlen;
            out.normal[0] = wn[0] * inv;
            out.normal[1] = wn[1] * inv;
            out.normal[2] = wn[2] * inv;
            out.has_normal = true;
        }
    }
    float view_z = 0.0f;
    if (need_clip) {
        float view[3];
        mul43(view_, world, view);
        view_z = view[2];
        const float v4[4] = {view[0], view[1], view[2], 1.0f};
        float clip[4];
        mul44(proj_, v4, clip);
        out.x = clip[0]; out.y = clip[1]; out.z = clip[2]; out.w = clip[3];
    } else if ((regs_[kFogEnable] & 1u) != 0) {
        view_z = view_.m[2] * world[0] + view_.m[5] * world[1] + view_.m[8] * world[2] + view_.m[11];
    }
    std::copy(world, world + 3, out.world);
    out.has_world = true;

    // Texture coordinates.
    const std::uint32_t map = regs_[kTexMapMode] & 3u;
    if (map == 1) {
        const std::uint32_t source = (regs_[kTexMapMode] >> 8u) & 3u; // 0 position, 1 uv, 2 normalized normal, 3 normal
        float src[3] = {model[0], model[1], model[2]};
        if (source == 1) { src[0] = in.uv[0]; src[1] = in.uv[1]; src[2] = 0; }
        if (source >= 2) std::copy(in.normal, in.normal + 3, src);
        float t[3];
        mul43(texgen_, src, t);
        out.u = t[2] != 0 ? t[0] / t[2] : t[0];
        out.v = t[2] != 0 ? t[1] / t[2] : t[1];
    } else {
        out.u = in.uv[0] * vp_setup_.tex_scale_u + vp_setup_.tex_offset_u;
        out.v = in.uv[1] * vp_setup_.tex_scale_v + vp_setup_.tex_offset_v;
    }

    // Color.
    if ((regs_[kLightingEnable] & 1u) != 0) {
        light(world, out.has_normal ? out.normal : wn, out, in);
    } else if (in.has_color) {
        out.r = in.color[0]; out.g = in.color[1]; out.b = in.color[2]; out.a = in.color[3];
    } else {
        out.r = vp_setup_.mat_ambient[0]; out.g = vp_setup_.mat_ambient[1];
        out.b = vp_setup_.mat_ambient[2]; out.a = vp_setup_.mat_ambient[3];
    }
    // Fog factor from view-space depth.
    if ((regs_[kFogEnable] & 1u) != 0) {
        out.fog = std::clamp((view_z + vp_setup_.fog1) * vp_setup_.fog2, 0.0f, 1.0f);
    }
    return out;
}

Vertex Ge::project_clip(const Vertex &v) const {
    Vertex out = v;
    float view[3], clip[4];
    mul43(view_, v.world, view);
    const float v4[4] = {view[0], view[1], view[2], 1.0f};
    mul44(proj_, v4, clip);
    out.x = clip[0];
    out.y = clip[1];
    out.z = clip[2];
    out.w = clip[3];
    return out;
}

Vertex Ge::to_screen(const Vertex &c) const {
    Vertex s = c;
    const float inv_w = c.w != 0 ? 1.0f / c.w : 1.0f;
    s.x = c.x * inv_w * vp_setup_.xscale + vp_setup_.xcenter - vp_setup_.offset_x;
    s.y = c.y * inv_w * vp_setup_.yscale + vp_setup_.ycenter - vp_setup_.offset_y;
    s.z = c.z * inv_w * vp_setup_.zscale + vp_setup_.zcenter;
    s.w = inv_w; // keep 1/w for perspective-correct interpolation
    return s;
}

// ---------------------------------------------------------------- primitives

std::uint64_t Ge::compute_static_draw_key(std::uint32_t vaddr, std::uint32_t iaddr, std::uint32_t vt, unsigned type,
                                          unsigned count, unsigned index_format, std::uint32_t vsize,
                                          std::uint32_t idx_stride, const std::uint8_t *vtx_base,
                                          const std::uint8_t *idx_ptr) {
    if (index_format == 0u) {
        if (vtx_base == nullptr || vsize == 0u) return 0u;
    } else {
        if (idx_ptr == nullptr || vsize == 0u) return 0u;
    }
    const bool lighting_on = (regs_[kLightingEnable] & 1u) != 0;
    std::uint64_t lhash = 0u;
    if (lighting_on) {
        if (light_hash_dirty_) {
            std::uint64_t h = XXH3_64bits(&regs_[kLightingEnable], 5u * sizeof(std::uint32_t));
            h = XXH3_64bits_withSeed(&regs_[kReverseNormal],
                                     (kLightColor0 + 12u - kReverseNormal) * sizeof(std::uint32_t), h);
            light_hash_ = h;
            light_hash_dirty_ = false;
        }
        lhash = light_hash_;
    } else {
        const std::uint32_t mat[2] = {regs_[kMaterialAmbient], regs_[kMaterialAlpha]};
        lhash = XXH3_64bits(mat, sizeof(mat));
    }
    struct Meta {
        std::uint32_t vaddr, iaddr, vt, count, type, map_mode;
        float uv[4];
        float world[12];
        std::uint64_t light_hash;
    } meta{};
    meta.vaddr = vaddr;
    meta.iaddr = index_format != 0u ? iaddr : 0u;
    meta.vt = vt;
    meta.count = count;
    meta.type = type;
    meta.map_mode = regs_[kTexMapMode] & 0x303u;
    meta.uv[0] = vp_setup_.tex_scale_u;
    meta.uv[1] = vp_setup_.tex_scale_v;
    meta.uv[2] = vp_setup_.tex_offset_u;
    meta.uv[3] = vp_setup_.tex_offset_v;
    // In quests the game folds the camera into every world matrix: an unlit mesh is the same whatever its matrix (the
    // backend applies it), but lighting works out colours in world space.
    if (lighting_on) std::copy(world_.m.begin(), world_.m.end(), meta.world);
    meta.light_hash = lhash;
    std::uint64_t h = XXH3_64bits(&meta, sizeof(meta));
    if ((regs_[kFogEnable] & 1u) != 0u) {
        struct FogKey {
            float fog1, fog2;
            float view[12];
        } fog_key{};
        fog_key.fog1 = vp_setup_.fog1;
        fog_key.fog2 = vp_setup_.fog2;
        std::copy(view_.m.begin(), view_.m.end(), fog_key.view);
        h = XXH3_64bits_withSeed(&fog_key, sizeof(fog_key), h);
    }
    if ((meta.map_mode & 3u) == 1u) {
        h = XXH3_64bits_withSeed(texgen_.m.data(), sizeof(texgen_.m), h);
    }
    if (index_format == 0u) {
        h = XXH3_64bits_withSeed(vtx_base, static_cast<std::size_t>(count) * vsize, h);
    } else {
        h = XXH3_64bits_withSeed(idx_ptr, static_cast<std::size_t>(count) * idx_stride, h);
        // Sample first, middle, and last indexed vertices to detect in-place dynamic VBO updates.
        const unsigned samples[3] = {0u, count / 2u, count - 1u};
        for (unsigned si : samples) {
            std::uint32_t idx = 0u;
            if (index_format == 1u) idx = idx_ptr[si];
            else if (index_format == 2u) {
                std::uint16_t v = 0u;
                std::memcpy(&v, idx_ptr + si * 2u, 2u);
                idx = v;
            } else {
                std::memcpy(&idx, idx_ptr + si * 4u, 4u);
            }
            const std::uint8_t *vp = host(vaddr + idx * vsize, vsize);
            if (vp == nullptr) return 0u;
            h = XXH3_64bits_withSeed(vp, vsize, h);
        }
    }
    return h != 0u ? h : 1u;
}

void Ge::draw_primitive(std::uint32_t data) {
    const unsigned type = (data >> 16u) & 7u;
    const unsigned count = data & 0xFFFFu;
    const std::uint32_t vt = regs_[kVertexType];
    const unsigned index_format = (vt >> 11u) & 3u;
    const bool through = (vt & (1u << 23u)) != 0;
    const unsigned morphs = ((vt >> 18u) & 7u) + 1u;
    if (vt != last_vt_) {
        last_layout_ = layout_for<VertexLayout>(vt);
        last_vt_ = vt;
    }
    const VertexLayout &layout = last_layout_;
    const std::uint32_t vsize = layout.size * morphs;
    std::uint32_t vaddr = regs_[kVaddr];
    std::uint32_t iaddr = regs_[kIaddr];
    ++stats_.primitives;
    stats_.vertices += count;

    // Refresh draw-constant float24 & material unpacks only when those registers changed.
    if (vp_dirty_) {
        vp_setup_.xscale = float24(regs_[kViewportXScale]);
        vp_setup_.yscale = float24(regs_[kViewportYScale]);
        vp_setup_.zscale = float24(regs_[kViewportZScale]);
        vp_setup_.xcenter = float24(regs_[kViewportXCenter]);
        vp_setup_.ycenter = float24(regs_[kViewportYCenter]);
        vp_setup_.zcenter = float24(regs_[kViewportZCenter]);
        vp_setup_.offset_x = static_cast<float>(regs_[kOffsetX] & 0xFFFFu) / 16.0f;
        vp_setup_.offset_y = static_cast<float>(regs_[kOffsetY] & 0xFFFFu) / 16.0f;
        vp_setup_.tex_scale_u = float24(regs_[kTexScaleU]);
        vp_setup_.tex_scale_v = float24(regs_[kTexScaleV]);
        vp_setup_.tex_offset_u = float24(regs_[kTexOffsetU]);
        vp_setup_.tex_offset_v = float24(regs_[kTexOffsetV]);
        vp_setup_.fog1 = float24(regs_[kFog1]);
        vp_setup_.fog2 = float24(regs_[kFog2]);
        unpack(regs_[kMaterialAmbient] | (regs_[kMaterialAlpha] << 24u), vp_setup_.mat_ambient);
        vp_dirty_ = false;
    }

    // Timing the drawing commands costs a clock read each; only with MHF_GE_TIMING=1 (the [perf] display list line).
    static const bool timed = std::getenv("MHF_GE_TIMING") != nullptr;
    const auto t_start = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    // Check for a native worker request at bounded intervals between draws.
    constexpr unsigned kYieldVertexBudget = 256u;
    bool yielded = false;
    std::chrono::steady_clock::time_point decode_start;
    if (backend_decode_yield_) {
        backend_decode_max_draw_ = std::max(backend_decode_max_draw_, count);
        backend_decode_vertices_ = std::min(kYieldVertexBudget, backend_decode_vertices_ + count);
        if (backend_list_access_ && count != 0 && backend_decode_vertices_ == kYieldVertexBudget) {
            backend_decode_vertices_ = 0;
            ++backend_decode_candidates_;
            yielded = backend_->try_yield_vertex_decode();
        }
    }
    const std::uint32_t target = regs_[kFramebufPtr] & 0x1FFFF0u;
    const bool clear_mode = (regs_[kClearMode] & 1u) != 0;
    const bool need_clip = through || backend_ == nullptr || type < 3 || type == 6 ||
                           backend_->wants_clip_coords(target, through, clear_mode);
    const std::uint32_t idx_stride = index_format == 1 ? 1u : index_format == 2 ? 2u : index_format == 3 ? 4u : 0u;
    const std::uint8_t *const idx_ptr = (idx_stride != 0u && count > 0u) ? host(iaddr, count * idx_stride) : nullptr;
    const std::uint8_t *const vtx_base = (index_format == 0u && count > 0u) ? host(vaddr, count * vsize) : nullptr;
    auto build_draw_info = [&](std::uint64_t static_key) {
        DrawInfo draw;
        draw.vertex_address = vaddr;
        draw.index_address = index_format != 0 ? iaddr : 0u;
        draw.vertex_type = vt;
        draw.texture_address = (regs_[kTextureMapEnable] & 1u) != 0
                                   ? (regs_[kTexAddr0] & 0xFFFFF0u) | ((regs_[kTexBufWidth0] & 0x0F0000u) << 8u)
                                   : 0u;
        draw.count = count;
        draw.layer = layer_;
        draw.primitive = static_cast<std::uint8_t>(type);
        draw.through = through;
        draw.clear = clear_mode;
        draw.actor_tag = active_draw_tag_;
        draw.skip_interp = draw.through || draw.clear;
        draw.target = target;
        draw.world = world_.m;
        draw.view = view_.m;
        draw.projection = proj_.m;
        draw.viewport = {vp_setup_.xscale, vp_setup_.yscale, vp_setup_.zscale,
                         vp_setup_.xcenter, vp_setup_.ycenter, vp_setup_.zcenter,
                         vp_setup_.offset_x, vp_setup_.offset_y};
        draw.static_cache_key = static_key;
        if (!through && ((vt >> 9u) & 3u) != 0) {
            const unsigned bc = ((vt >> 14u) & 7u) + 1u;
            draw.bone_count = static_cast<std::uint8_t>(bc);
            for (unsigned bi = 0; bi < bc; ++bi) draw.bones[bi] = bones_[bi].m;
        }
        return draw;
    };
    // Before the static path too: it returns early, and a granted hand-over must not keep the lock.
    if (yielded) {
        backend_->end_list_recording();
        backend_list_access_ = false;
        decode_start = std::chrono::steady_clock::now();
    }
    std::uint64_t static_cache_key = 0u;
    if (!need_clip && !through && !clear_mode && count >= 3u && type >= 3u && type <= 5u &&
        ((vt >> 9u) & 3u) == 0u && morphs == 1u && (regs_[kZWriteDisable] & 1u) == 0u) {
        static_cache_key = compute_static_draw_key(vaddr, iaddr, vt, type, count, index_format,
                                                   vsize, idx_stride, vtx_base, idx_ptr);
        if (static_cache_key != 0u && backend_->find_static_draw(static_cache_key)) {
            const DrawInfo draw = build_draw_info(0u);
            begin_backend_list();
            if (backend_->replay_static_draw(*this, draw, static_cache_key)) {
                if (index_format == 0u) regs_[kVaddr] = vaddr + count * vsize;
                else regs_[kIaddr] = iaddr + count * idx_stride;
                if (timed) {
                    const auto t_end = std::chrono::steady_clock::now();
                    stats_.assemble_ns += static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(t_end - t_start).count());
                }
                return;
            }
        }
    }
    if (count > 0 && !through && (regs_[kLightingEnable] & 1u) != 0 && light_dirty_) {
        prepare_lighting();
        light_dirty_ = false;
    }
    std::vector<Vertex> &verts = verts_;
    verts.resize(count);
    for (unsigned i = 0; i < count; ++i) {
        std::uint32_t index = i;
        if (index_format == 1) {
            index = idx_ptr != nullptr ? idx_ptr[i] : rd8(iaddr + i);
        } else if (index_format == 2) {
            if (idx_ptr != nullptr) {
                std::uint16_t v = 0;
                std::memcpy(&v, idx_ptr + i * 2u, 2);
                index = v;
            } else {
                index = rd16(iaddr + i * 2u);
            }
        } else if (index_format == 3) {
            if (idx_ptr != nullptr) {
                std::memcpy(&index, idx_ptr + i * 4u, 4);
            } else {
                index = rd32(iaddr + i * 4u);
            }
        }
        const std::uint32_t src_addr = vaddr + index * vsize;
        const std::uint8_t *const vtx_ptr = vtx_base != nullptr ? vtx_base + i * vsize : nullptr;
        const auto decoded = decode_vertex(src_addr, layout, vtx_ptr);
        verts[i] = transform(decoded, need_clip);
        verts[i].source = src_addr;
    }
    if (yielded) {
        ++backend_decode_yields_;
        backend_unlocked_decode_us_ += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - decode_start).count());
    }
    const auto t_vertices = timed ? std::chrono::steady_clock::now() : t_start;
    if (backend_ != nullptr) {
        const DrawInfo draw = build_draw_info(static_cache_key);
        begin_backend_list();
        backend_->draw_started(draw);
    }
    // The vertex (or index) pointer advances past what was consumed.
    if (index_format == 0) regs_[kVaddr] = vaddr + count * vsize;
    else regs_[kIaddr] = iaddr + count * (index_format == 1 ? 1u : index_format == 2 ? 2u : 4u);

    auto tri = [&](const Vertex &a, const Vertex &b, const Vertex &c) {
        if (through) draw_triangle_screen(a, b, c);
        else draw_triangle(a, b, c);
    };
    switch (type) {
    case 0:
        for (const auto &v : verts) draw_point(through ? v : to_screen(v));
        break;
    case 1:
        for (unsigned i = 0; i + 1 < count; i += 2)
            draw_line(through ? verts[i] : to_screen(verts[i]), through ? verts[i + 1] : to_screen(verts[i + 1]));
        break;
    case 2:
        for (unsigned i = 0; i + 1 < count; ++i)
            draw_line(through ? verts[i] : to_screen(verts[i]), through ? verts[i + 1] : to_screen(verts[i + 1]));
        break;
    case 3:
        for (unsigned i = 0; i + 2 < count; i += 3) tri(verts[i], verts[i + 1], verts[i + 2]);
        break;
    case 4:
        for (unsigned i = 0; i + 2 < count; ++i) {
            if ((i & 1u) == 0) tri(verts[i], verts[i + 1], verts[i + 2]);
            else tri(verts[i + 1], verts[i], verts[i + 2]);
        }
        break;
    case 5:
        for (unsigned i = 1; i + 1 < count; ++i) tri(verts[0], verts[i], verts[i + 1]);
        break;
    case 6:
        for (unsigned i = 0; i + 1 < count; i += 2)
            draw_sprite(through ? verts[i] : to_screen(verts[i]), through ? verts[i + 1] : to_screen(verts[i + 1]));
        break;
    default:
        break;
    }
    if (!timed) return;
    const auto t_end = std::chrono::steady_clock::now();
    stats_.transform_ns += static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t_vertices - t_start).count());
    stats_.assemble_ns += static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(t_end - t_vertices).count());
}

void Ge::draw_bezier_or_spline(std::uint32_t cmd, std::uint32_t) {
    static bool said = false;
    if (!said) {
        said = true;
        std::fprintf(stderr, "[ge] %s patches are not drawn yet\n", cmd == kBezier ? "Bezier" : "spline");
    }
}

// Like the PSP: a triangle is clipped only against the near plane (clip-space z = -w); any other vertex must land
// inside the GE's 4096x4096 screen coordinate space (before the screen offset), or the whole triangle is dropped.
// Games rely on this culling: the alternative (clipping at w ~ 0) produces huge stretched triangles.
void Ge::draw_triangle(const Vertex &a, const Vertex &b, const Vertex &c) {
    if (backend_ != nullptr && backend_->triangle_unclipped(*this, a, b, c)) {
        return;
    }
    const Vertex pa = (a.w == 1.0f && a.x == 0.0f && a.y == 0.0f && a.z == 0.0f && a.has_world) ? project_clip(a) : a;
    const Vertex pb = (b.w == 1.0f && b.x == 0.0f && b.y == 0.0f && b.z == 0.0f && b.has_world) ? project_clip(b) : b;
    const Vertex pc = (c.w == 1.0f && c.x == 0.0f && c.y == 0.0f && c.z == 0.0f && c.has_world) ? project_clip(c) : c;
    const Vertex *const in[3] = {&pa, &pb, &pc};
    const float offset_x = vp_setup_.offset_x;
    const float offset_y = vp_setup_.offset_y;
    bool any_clipped = false;
    Vertex screen[3]; // each vertex is taken to the screen once: for the guard band test and, unclipped, for drawing
    for (int i = 0; i < 3; ++i) {
        const Vertex &v = *in[i];
        const bool inside = v.z > -v.w && v.w > 0.0f;
        if (!inside) {
            any_clipped = true;
            continue;
        }
        screen[i] = to_screen(v);
        const float sx = screen[i].x + offset_x, sy = screen[i].y + offset_y;
        if (!(sx >= 0.0f && sx < 4096.0f && sy >= 0.0f && sy < 4096.0f)) return; // outside the guard band
    }
    if (!any_clipped) {
        draw_triangle_screen(screen[0], screen[1], screen[2]);
        return;
    }
    Vertex out[4];
    int n = 0;
    for (int i = 0; i < 3; ++i) {
        const Vertex &p = *in[i];
        const Vertex &q = *in[(i + 1) % 3];
        const float dp = p.z + p.w, dq = q.z + q.w; // signed distance to the near plane
        const bool pin = dp > 0.0f && p.w > 0.0f, qin = dq > 0.0f && q.w > 0.0f;
        if (pin) out[n++] = p;
        if (pin != qin && dp != dq) {
            Vertex v = lerp(p, q, dp / (dp - dq));
            if (v.w <= 0.0f) continue;
            out[n++] = v;
        }
    }
    if (n < 3) return;
    Vertex s[4];
    for (int i = 0; i < n; ++i) s[i] = to_screen(out[i]);
    draw_triangle_screen(s[0], s[1], s[2]);
    if (n == 4) draw_triangle_screen(s[0], s[2], s[3]);
}

void Ge::draw_triangle_screen(const Vertex &a, const Vertex &b, const Vertex &c) {
    if (backend_ != nullptr) {
        backend_->triangle(*this, a, b, c);
        return;
    }
    const float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    if (area == 0.0f || !std::isfinite(area)) return;
    // Culling is left to depth testing for now; the PSP's face orientation rule needs checking on hardware.
    const int sx1 = static_cast<int>(regs_[kScissor1] & 0x3FFu), sy1 = static_cast<int>((regs_[kScissor1] >> 10u) & 0x3FFu);
    const int sx2 = static_cast<int>(regs_[kScissor2] & 0x3FFu), sy2 = static_cast<int>((regs_[kScissor2] >> 10u) & 0x3FFu);
    const int minx = std::max(sx1, static_cast<int>(std::floor(std::min({a.x, b.x, c.x}))));
    const int maxx = std::min(sx2, static_cast<int>(std::ceil(std::max({a.x, b.x, c.x}))));
    const int miny = std::max(sy1, static_cast<int>(std::floor(std::min({a.y, b.y, c.y}))));
    const int maxy = std::min(sy2, static_cast<int>(std::ceil(std::max({a.y, b.y, c.y}))));
    if (minx > maxx || miny > maxy) return;
    const bool flat = (regs_[kShadeMode] & 1u) == 0;
    const bool through = (regs_[kVertexType] & (1u << 23u)) != 0;
    const float inv_area = 1.0f / area;
    for (int y = miny; y <= maxy; ++y) {
        for (int x = minx; x <= maxx; ++x) {
            const float px = static_cast<float>(x) + 0.5f, py = static_cast<float>(y) + 0.5f;
            float w0 = ((b.x - px) * (c.y - py) - (b.y - py) * (c.x - px)) * inv_area;
            float w1 = ((c.x - px) * (a.y - py) - (c.y - py) * (a.x - px)) * inv_area;
            float w2 = 1.0f - w0 - w1;
            if (w0 < 0 || w1 < 0 || w2 < 0) continue;
            const float z = w0 * a.z + w1 * b.z + w2 * c.z;
            // Perspective-correct attributes (w holds 1/w; through mode has w = 1).
            float p0 = w0, p1 = w1, p2 = w2;
            if (!through) {
                const float q = w0 * a.w + w1 * b.w + w2 * c.w;
                if (q != 0) {
                    p0 = w0 * a.w / q;
                    p1 = w1 * b.w / q;
                    p2 = w2 * c.w / q;
                }
            }
            const float u = p0 * a.u + p1 * b.u + p2 * c.u;
            const float v = p0 * a.v + p1 * b.v + p2 * c.v;
            float color[4], secondary[3];
            if (flat) {
                color[0] = c.r; color[1] = c.g; color[2] = c.b; color[3] = c.a;
                secondary[0] = c.sr; secondary[1] = c.sg; secondary[2] = c.sb;
            } else {
                color[0] = p0 * a.r + p1 * b.r + p2 * c.r;
                color[1] = p0 * a.g + p1 * b.g + p2 * c.g;
                color[2] = p0 * a.b + p1 * b.b + p2 * c.b;
                color[3] = p0 * a.a + p1 * b.a + p2 * c.a;
                secondary[0] = p0 * a.sr + p1 * b.sr + p2 * c.sr;
                secondary[1] = p0 * a.sg + p1 * b.sg + p2 * c.sg;
                secondary[2] = p0 * a.sb + p1 * b.sb + p2 * c.sb;
            }
            const float fog = p0 * a.fog + p1 * b.fog + p2 * c.fog;
            shade_pixel(x, y, z, u, v, color, secondary, fog);
        }
    }
}

void Ge::draw_sprite(const Vertex &a, const Vertex &b) {
    if (backend_ != nullptr) {
        backend_->sprite(*this, a, b);
        return;
    }
    // Rectangle from the top-left vertex to the bottom-right one, with b's color; texture coordinates
    // interpolate linearly across it.
    const int sx1 = static_cast<int>(regs_[kScissor1] & 0x3FFu), sy1 = static_cast<int>((regs_[kScissor1] >> 10u) & 0x3FFu);
    const int sx2 = static_cast<int>(regs_[kScissor2] & 0x3FFu), sy2 = static_cast<int>((regs_[kScissor2] >> 10u) & 0x3FFu);
    const float x0 = std::min(a.x, b.x), x1 = std::max(a.x, b.x);
    const float y0 = std::min(a.y, b.y), y1 = std::max(a.y, b.y);
    const float u0 = a.x <= b.x ? a.u : b.u, u1 = a.x <= b.x ? b.u : a.u;
    const float v0 = a.y <= b.y ? a.v : b.v, v1 = a.y <= b.y ? b.v : a.v;
    const int ix0 = std::max(sx1, static_cast<int>(std::floor(x0))), ix1 = std::min(sx2, static_cast<int>(std::ceil(x1)) - 1);
    const int iy0 = std::max(sy1, static_cast<int>(std::floor(y0))), iy1 = std::min(sy2, static_cast<int>(std::ceil(y1)) - 1);
    const float color[4] = {b.r, b.g, b.b, b.a};
    const float secondary[3] = {b.sr, b.sg, b.sb};
    const float dx = x1 - x0 != 0 ? x1 - x0 : 1.0f, dy = y1 - y0 != 0 ? y1 - y0 : 1.0f;
    for (int y = iy0; y <= iy1; ++y) {
        const float ty = (static_cast<float>(y) + 0.5f - y0) / dy;
        for (int x = ix0; x <= ix1; ++x) {
            const float tx = (static_cast<float>(x) + 0.5f - x0) / dx;
            shade_pixel(x, y, b.z, u0 + (u1 - u0) * tx, v0 + (v1 - v0) * ty, color, secondary, b.fog);
        }
    }
}

void Ge::draw_line(const Vertex &a, const Vertex &b) {
    if (backend_ != nullptr) {
        // A one-pixel-wide quad along the line.
        const float dx = b.x - a.x, dy = b.y - a.y;
        const float len = std::sqrt(dx * dx + dy * dy);
        if (len <= 0.0f) return;
        const float nx = -dy / len * 0.5f, ny = dx / len * 0.5f;
        Vertex p0 = a, p1 = a, p2 = b, p3 = b;
        for (Vertex *v : {&p0, &p1, &p2, &p3}) v->has_world = false; // offset on screen: cannot be placed again
        p0.x += nx; p0.y += ny; p1.x -= nx; p1.y -= ny;
        p2.x += nx; p2.y += ny; p3.x -= nx; p3.y -= ny;
        backend_->triangle(*this, p0, p1, p2);
        backend_->triangle(*this, p1, p3, p2);
        return;
    }
    const float dx = b.x - a.x, dy = b.y - a.y;
    const int steps = static_cast<int>(std::max(std::fabs(dx), std::fabs(dy)));
    for (int i = 0; i <= steps; ++i) {
        const float t = steps > 0 ? static_cast<float>(i) / static_cast<float>(steps) : 0.0f;
        Vertex p = lerp(a, b, t);
        draw_point(p);
    }
}

void Ge::draw_point(const Vertex &p) {
    if (backend_ != nullptr) {
        Vertex a = p, b = p;
        a.has_world = b.has_world = false;
        b.x += 1.0f;
        b.y += 1.0f;
        backend_->sprite(*this, a, b);
        return;
    }
    const int x = static_cast<int>(p.x), y = static_cast<int>(p.y);
    const int sx1 = static_cast<int>(regs_[kScissor1] & 0x3FFu), sy1 = static_cast<int>((regs_[kScissor1] >> 10u) & 0x3FFu);
    const int sx2 = static_cast<int>(regs_[kScissor2] & 0x3FFu), sy2 = static_cast<int>((regs_[kScissor2] >> 10u) & 0x3FFu);
    if (x < sx1 || x > sx2 || y < sy1 || y > sy2) return;
    const float color[4] = {p.r, p.g, p.b, p.a};
    const float secondary[3] = {p.sr, p.sg, p.sb};
    shade_pixel(x, y, p.z, p.u, p.v, color, secondary, p.fog);
}

// ---------------------------------------------------------------- per-pixel pipeline

void Ge::shade_pixel(int x, int y, float zf, float u, float v, const float color_in[4], const float secondary[3],
                     float fog) {
    if (x < 0 || y < 0 || x >= 1024 || y >= 1024) return;
    ++stats_.pixels;
    const int z = static_cast<int>(std::clamp(zf, 0.0f, 65535.0f));
    const std::uint32_t zbuf = kVram | (regs_[kZbufPtr] & 0x1FFFF0u);
    const std::uint32_t zstride = regs_[kZbufWidth] & 0x7FCu;
    const std::uint32_t zaddr = zbuf + (static_cast<std::uint32_t>(y) * zstride + static_cast<std::uint32_t>(x)) * 2u;
    const bool clear = (regs_[kClearMode] & 1u) != 0;

    if (clear) {
        const std::uint32_t c = pack(color_in[0], color_in[1], color_in[2], color_in[3]);
        std::uint32_t mask = 0;
        if ((regs_[kClearMode] & 0x100u) != 0) mask |= 0x00FFFFFFu;
        if ((regs_[kClearMode] & 0x200u) != 0) mask |= 0xFF000000u;
        if (mask != 0) write_pixel(x, y, c, mask);
        if ((regs_[kClearMode] & 0x400u) != 0 && zstride != 0) wr16(zaddr, static_cast<std::uint16_t>(z));
        return;
    }

    // Depth range.
    const int minz = static_cast<int>(regs_[kMinZ] & 0xFFFFu), maxz = static_cast<int>(regs_[kMaxZ] & 0xFFFFu);
    const bool through = (regs_[kVertexType] & (1u << 23u)) != 0;
    if (!through && maxz != 0 && (z < minz || z > maxz)) return;

    float c[4] = {color_in[0], color_in[1], color_in[2], color_in[3]};
    if ((regs_[kTextureMapEnable] & 1u) != 0) {
        float t[4];
        if (through) {
            const std::uint32_t size = regs_[kTexSize0];
            const float w = static_cast<float>(1u << (size & 0xFu)), h = static_cast<float>(1u << ((size >> 8u) & 0xFu));
            sample_texture(u / w, v / h, t);
        } else {
            sample_texture(u, v, t);
        }
        const std::uint32_t func = regs_[kTexFunc];
        const bool rgba = (func & 0x100u) != 0;
        float env[4];
        unpack(regs_[kTexEnvColor], env);
        switch (func & 7u) {
        case 0: // modulate
            for (int i = 0; i < 3; ++i) c[i] = c[i] * t[i] / 255.0f;
            if (rgba) c[3] = c[3] * t[3] / 255.0f;
            break;
        case 1: // decal
            for (int i = 0; i < 3; ++i) c[i] = rgba ? (c[i] * (255.0f - t[3]) + t[i] * t[3]) / 255.0f : t[i];
            break;
        case 2: // blend with the environment color
            for (int i = 0; i < 3; ++i) c[i] = (c[i] * (255.0f - t[i]) + env[i] * t[i]) / 255.0f;
            if (rgba) c[3] = c[3] * t[3] / 255.0f;
            break;
        case 3: // replace
            for (int i = 0; i < 3; ++i) c[i] = t[i];
            if (rgba) c[3] = t[3];
            break;
        default: // add
            for (int i = 0; i < 3; ++i) c[i] = c[i] + t[i];
            if (rgba) c[3] = c[3] * t[3] / 255.0f;
            break;
        }
        if ((func & 0x10000u) != 0) for (int i = 0; i < 3; ++i) c[i] *= 2.0f;
    }
    for (int i = 0; i < 3; ++i) c[i] = std::min(255.0f, c[i] + secondary[i]);
    if ((regs_[kFogEnable] & 1u) != 0 && !through) {
        float fc[4];
        unpack(regs_[kFogColor], fc);
        for (int i = 0; i < 3; ++i) c[i] = c[i] * fog + fc[i] * (1.0f - fog);
    }

    // Alpha test.
    if ((regs_[kAlphaTestEnable] & 1u) != 0) {
        const std::uint32_t at = regs_[kAlphaTest];
        const int mask = static_cast<int>((at >> 16u) & 0xFFu);
        const int ref = static_cast<int>((at >> 8u) & 0xFFu) & mask;
        const int a = static_cast<int>(std::clamp(c[3], 0.0f, 255.0f)) & mask;
        if (!compare(at, a, ref)) return;
    }
    // Depth test.
    if ((regs_[kZTestEnable] & 1u) != 0 && zstride != 0) {
        const int stored = rd16(zaddr);
        if (!compare(regs_[kZTest], z, stored)) return;
        if ((regs_[kZWriteDisable] & 1u) == 0) wr16(zaddr, static_cast<std::uint16_t>(z));
    }

    // Blending.
    if ((regs_[kAlphaBlendEnable] & 1u) != 0) {
        float d[4];
        unpack(read_pixel(x, y), d);
        const std::uint32_t mode = regs_[kBlendMode];
        const float sa = c[3] / 255.0f, da = d[3] / 255.0f;
        auto factor = [&](unsigned f, bool is_a, float out[3]) {
            float fix[4];
            unpack(is_a ? regs_[kBlendFixedA] : regs_[kBlendFixedB], fix);
            const float *other = is_a ? d : c; // "color" factors use the other side's color
            switch (f) {
            case 0: for (int i = 0; i < 3; ++i) out[i] = other[i] / 255.0f; break;
            case 1: for (int i = 0; i < 3; ++i) out[i] = 1.0f - other[i] / 255.0f; break;
            case 2: out[0] = out[1] = out[2] = sa; break;
            case 3: out[0] = out[1] = out[2] = 1.0f - sa; break;
            case 4: out[0] = out[1] = out[2] = da; break;
            case 5: out[0] = out[1] = out[2] = 1.0f - da; break;
            case 6: out[0] = out[1] = out[2] = 2.0f * sa; break;
            case 7: out[0] = out[1] = out[2] = 1.0f - 2.0f * sa; break;
            case 8: out[0] = out[1] = out[2] = 2.0f * da; break;
            case 9: out[0] = out[1] = out[2] = 1.0f - 2.0f * da; break;
            default: for (int i = 0; i < 3; ++i) out[i] = fix[i] / 255.0f; break;
            }
        };
        float fa[3], fb[3];
        factor(mode & 0xFu, true, fa);
        factor((mode >> 4u) & 0xFu, false, fb);
        for (int i = 0; i < 3; ++i) {
            const float s = c[i] * fa[i], dd = d[i] * fb[i];
            switch ((mode >> 8u) & 0xFu) {
            case 0: c[i] = s + dd; break;
            case 1: c[i] = s - dd; break;
            case 2: c[i] = dd - s; break;
            case 3: c[i] = std::min(c[i], d[i]); break;
            case 4: c[i] = std::max(c[i], d[i]); break;
            default: c[i] = std::fabs(c[i] - d[i]); break;
            }
        }
    }
    // The alpha channel holds stencil on the PSP; without stencil emulation keep what the fragment says.
    const std::uint32_t rgb_mask = ~regs_[kMaskRgb] & 0x00FFFFFFu;
    const std::uint32_t a_mask = ((~regs_[kMaskAlpha] & 0xFFu) << 24u);
    const std::uint32_t write_mask = rgb_mask | ((regs_[kStencilTestEnable] & 1u) != 0 ? 0u : a_mask);
    write_pixel(x, y, pack(c[0], c[1], c[2], c[3]), write_mask);
}

// ---------------------------------------------------------------- framebuffer

std::uint32_t Ge::read_pixel(int x, int y) const {
    const std::uint32_t fb = kVram | (regs_[kFramebufPtr] & 0x1FFFF0u);
    const std::uint32_t stride = regs_[kFramebufWidth] & 0x7FCu;
    const std::uint32_t format = regs_[kFramebufPixFormat] & 3u;
    const std::uint32_t index = static_cast<std::uint32_t>(y) * stride + static_cast<std::uint32_t>(x);
    if (format == 3) return rd32(fb + index * 4u);
    return decode16(rd16(fb + index * 2u), format);
}

void Ge::write_pixel(int x, int y, std::uint32_t abgr, std::uint32_t write_mask) {
    const std::uint32_t fb = kVram | (regs_[kFramebufPtr] & 0x1FFFF0u);
    const std::uint32_t stride = regs_[kFramebufWidth] & 0x7FCu;
    if (stride == 0 || static_cast<std::uint32_t>(x) >= stride) return;
    const std::uint32_t format = regs_[kFramebufPixFormat] & 3u;
    const std::uint32_t index = static_cast<std::uint32_t>(y) * stride + static_cast<std::uint32_t>(x);
    if (format == 3) {
        const std::uint32_t a = fb + index * 4u;
        const std::uint32_t old = write_mask == 0xFFFFFFFFu ? 0u : rd32(a);
        wr32(a, (abgr & write_mask) | (old & ~write_mask));
    } else {
        const std::uint32_t a = fb + index * 2u;
        std::uint32_t value = abgr;
        if (write_mask != 0xFFFFFFFFu) {
            const std::uint32_t old = decode16(rd16(a), format);
            value = (abgr & write_mask) | (old & ~write_mask);
        }
        wr16(a, static_cast<std::uint16_t>(encode16(value, format)));
    }
}

void Ge::block_transfer(std::uint32_t data) {
    if (backend_) begin_backend_list();
    ++stats_.transfers;
    const std::uint32_t bpp = (data & 1u) != 0 ? 4u : 2u;
    const std::uint32_t src = (regs_[kTransferSrc] & 0xFFFFF0u) | ((regs_[kTransferSrcW] & 0xFF0000u) << 8u);
    const std::uint32_t dst = (regs_[kTransferDst] & 0xFFFFF0u) | ((regs_[kTransferDstW] & 0xFF0000u) << 8u);
    const std::uint32_t src_stride = regs_[kTransferSrcW] & 0x7F8u;
    const std::uint32_t dst_stride = regs_[kTransferDstW] & 0x7F8u;
    const std::uint32_t sx = regs_[kTransferSrcPos] & 0x3FFu, sy = (regs_[kTransferSrcPos] >> 10u) & 0x3FFu;
    const std::uint32_t dx = regs_[kTransferDstPos] & 0x3FFu, dy = (regs_[kTransferDstPos] >> 10u) & 0x3FFu;
    const std::uint32_t w = (regs_[kTransferSize] & 0x3FFu) + 1u, h = ((regs_[kTransferSize] >> 10u) & 0x3FFu) + 1u;
    const std::uint32_t from_base = src + (sy * src_stride + sx) * bpp;
    const std::uint32_t from_end = from_base + (h > 0u ? (h - 1u) * src_stride : 0u) * bpp + w * bpp;
    const std::uint32_t to_base = dst + (dy * dst_stride + dx) * bpp;
    const bool reverse = (to_base > from_base && to_base < from_end);
    for (std::uint32_t i = 0; i < h; ++i) {
        const std::uint32_t y = reverse ? (h - 1u - i) : i;
        const std::uint8_t *from = host(src + ((sy + y) * src_stride + sx) * bpp, w * bpp);
        std::uint8_t *to = host(dst + ((dy + y) * dst_stride + dx) * bpp, w * bpp);
        if (from != nullptr && to != nullptr) std::memmove(to, from, w * bpp);
    }
    if (backend_ != nullptr) backend_->block_transfer(src, src_stride, sx, sy, dst, dst_stride, dx, dy, w, h, bpp);
}

// ---------------------------------------------------------------- textures

void Ge::load_clut(std::uint32_t data) {
    const std::uint32_t address = (regs_[kClutAddr] & 0xFFFFF0u) | ((regs_[kClutAddrUpper] & 0x0F0000u) << 8u);
    const std::uint32_t bytes = std::min<std::uint32_t>((data & 0x3Fu) * 32u, 1024u);
    clut_last_bytes_ = bytes;
    clut_max_bytes_ = std::max(clut_max_bytes_, bytes);
    if (const std::uint8_t *src = host(address, bytes)) {
        if (bytes == 0u || std::memcmp(clut_.data(), src, bytes) == 0) return;
        std::memcpy(clut_.data(), src, bytes);
    } else {
        bool changed = false;
        for (std::uint32_t i = 0; i < bytes / 4u; ++i) {
            const std::uint32_t w = rd32(address + i * 4u);
            if (clut_[i] != w) {
                clut_[i] = w;
                changed = true;
            }
        }
        if (!changed) return;
    }
    ++clut_generation_;
    ++state_generation_;
}

std::uint32_t Ge::clut_lookup(std::uint32_t index) const {
    const std::uint32_t cf = regs_[kClutFormat];
    const std::uint32_t format = cf & 3u;
    const std::uint32_t shift = (cf >> 2u) & 0x1Fu;
    const std::uint32_t mask = (cf >> 8u) & 0xFFu;
    const std::uint32_t start = ((cf >> 16u) & 0x1Fu) * 16u;
    const std::uint32_t i = (((index >> shift) & mask) | start) & 0x1FFu;
    if (format == 3) return clut_[i & 0xFFu];
    const std::uint32_t word = clut_[(i >> 1u) & 0xFFu];
    return decode16((i & 1u) != 0 ? word >> 16u : word & 0xFFFFu, format);
}

std::uint32_t Ge::fetch_texel(int level, int x, int y) const {
    const auto lv = static_cast<std::uint32_t>(level);
    const std::uint32_t addr = (regs_[kTexAddr0 + lv] & 0xFFFFF0u) | ((regs_[kTexBufWidth0 + lv] & 0x0F0000u) << 8u);
    const std::uint32_t stride = regs_[kTexBufWidth0 + lv] & 0x7FFu;
    const std::uint32_t format = regs_[kTexFormat] & 0xFu;
    const bool swizzled = (regs_[kTexMode] & 1u) != 0;
    const auto ux = static_cast<std::uint32_t>(x), uy = static_cast<std::uint32_t>(y);

    // DXT formats: 4x4 blocks, colors first then indices in PSP order.
    if (format >= 8 && format <= 10) {
        const std::uint32_t block_bytes = format == 8 ? 8u : 16u;
        const std::uint32_t blocks_per_row = std::max(1u, stride / 4u);
        const std::uint32_t block = addr + ((uy / 4u) * blocks_per_row + ux / 4u) * block_bytes;
        const std::uint32_t color_block = block + (format == 8 ? 0u : 8u);
        const std::uint32_t lines = rd32(color_block);
        const std::uint32_t c0 = rd16(color_block + 4), c1 = rd16(color_block + 6);
        const std::uint32_t sel = (lines >> (((uy & 3u) * 4u + (ux & 3u)) * 2u)) & 3u;
        float a[4], b[4];
        unpack(decode16(c0, 0), a);
        unpack(decode16(c1, 0), b);
        std::uint32_t out;
        if (sel == 0) out = pack(a[0], a[1], a[2], 255);
        else if (sel == 1) out = pack(b[0], b[1], b[2], 255);
        else if (c0 > c1 || format != 8) {
            const float t = sel == 2 ? 1.0f / 3.0f : 2.0f / 3.0f;
            out = pack(a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t, a[2] + (b[2] - a[2]) * t, 255);
        } else {
            out = sel == 2 ? pack((a[0] + b[0]) / 2, (a[1] + b[1]) / 2, (a[2] + b[2]) / 2, 255) : 0u;
        }
        if (format == 9) {
            const std::uint32_t alpha = (rd16(block + (uy & 3u) * 2u) >> ((ux & 3u) * 4u)) & 0xFu;
            out = (out & 0x00FFFFFFu) | (expand4(alpha) << 24u);
        } else if (format == 10) {
            const std::uint32_t a0 = rd8(block + 6), a1 = rd8(block + 7);
            const std::uint64_t bits = rd32(block) | (static_cast<std::uint64_t>(rd16(block + 4)) << 32u);
            const std::uint32_t code = static_cast<std::uint32_t>(bits >> (((uy & 3u) * 4u + (ux & 3u)) * 3u)) & 7u;
            std::uint32_t alpha;
            if (code == 0) alpha = a0;
            else if (code == 1) alpha = a1;
            else if (a0 > a1) alpha = ((8u - code) * a0 + (code - 1u) * a1) / 7u;
            else alpha = code == 6 ? 0u : code == 7 ? 255u : ((6u - code) * a0 + (code - 1u) * a1) / 5u;
            out = (out & 0x00FFFFFFu) | (alpha << 24u);
        }
        return out;
    }

    // Bits per texel.
    static constexpr std::uint32_t bits_for[8] = {16, 16, 16, 32, 4, 8, 16, 32};
    const std::uint32_t bits = bits_for[format & 7u];
    const std::uint32_t row_bytes = stride * bits / 8u;
    const std::uint32_t xbyte = ux * bits / 8u;
    std::uint32_t offset;
    if (swizzled) {
        const std::uint32_t blocks_per_row = std::max(1u, row_bytes / 16u);
        offset = ((uy / 8u) * blocks_per_row + xbyte / 16u) * 128u + (uy % 8u) * 16u + (xbyte % 16u);
    } else {
        offset = uy * row_bytes + xbyte;
    }
    const std::uint32_t a = addr + offset;
    switch (format) {
    case 0: case 1: case 2: return decode16(rd16(a), format);
    case 3: return rd32(a);
    case 4: return clut_lookup((rd8(a) >> ((ux & 1u) * 4u)) & 0xFu);
    case 5: return clut_lookup(rd8(a));
    case 6: return clut_lookup(rd16(a));
    default: return clut_lookup(rd32(a));
    }
}

void Ge::sample_texture(float u, float v, float out[4]) const {
    const std::uint32_t size = regs_[kTexSize0];
    const int w = 1 << (size & 0xFu), h = 1 << ((size >> 8u) & 0xFu);
    const bool clamp_u = (regs_[kTexWrap] & 1u) != 0, clamp_v = (regs_[kTexWrap] & 0x100u) != 0;
    auto wrap = [](int c, int n, bool clampit) {
        if (clampit) return std::clamp(c, 0, n - 1);
        return c & (n - 1);
    };
    const bool linear = (regs_[kTexFilter] & 0x100u) != 0; // magnification filter
    const float fx = u * static_cast<float>(w) - (linear ? 0.5f : 0.0f);
    const float fy = v * static_cast<float>(h) - (linear ? 0.5f : 0.0f);
    if (!linear) {
        unpack(fetch_texel(0, wrap(static_cast<int>(std::floor(fx)), w, clamp_u),
                           wrap(static_cast<int>(std::floor(fy)), h, clamp_v)), out);
        return;
    }
    const int x0 = static_cast<int>(std::floor(fx)), y0 = static_cast<int>(std::floor(fy));
    const float tx = fx - static_cast<float>(x0), ty = fy - static_cast<float>(y0);
    float c00[4], c10[4], c01[4], c11[4];
    unpack(fetch_texel(0, wrap(x0, w, clamp_u), wrap(y0, h, clamp_v)), c00);
    unpack(fetch_texel(0, wrap(x0 + 1, w, clamp_u), wrap(y0, h, clamp_v)), c10);
    unpack(fetch_texel(0, wrap(x0, w, clamp_u), wrap(y0 + 1, h, clamp_v)), c01);
    unpack(fetch_texel(0, wrap(x0 + 1, w, clamp_u), wrap(y0 + 1, h, clamp_v)), c11);
    for (int i = 0; i < 4; ++i) {
        const float top = c00[i] + (c10[i] - c00[i]) * tx;
        const float bottom = c01[i] + (c11[i] - c01[i]) * tx;
        out[i] = top + (bottom - top) * ty;
    }
}

} // namespace mhf::psp::gpu

namespace mhf::psp::gpu {

// ---------------------------------------------------------------- texture access for backends

Ge::TextureInfo Ge::texture_info() const {
    TextureInfo t;
    t.address = (regs_[kTexAddr0] & 0xFFFFF0u) | ((regs_[kTexBufWidth0] & 0x0F0000u) << 8u);
    t.stride = regs_[kTexBufWidth0] & 0x7FFu;
    t.format = regs_[kTexFormat] & 0xFu;
    t.width = 1u << std::min<std::uint32_t>(regs_[kTexSize0] & 0xFu, 9u);
    t.height = 1u << std::min<std::uint32_t>((regs_[kTexSize0] >> 8u) & 0xFu, 9u);
    t.swizzled = (regs_[kTexMode] & 1u) != 0;
    static constexpr std::uint32_t bits_for[11] = {16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8};
    if (t.format >= 8u && t.format <= 10u) {
        const std::uint32_t block_bytes = t.format == 8u ? 8u : 16u;
        const std::uint32_t blocks_per_row = std::max(1u, t.stride / 4u);
        const std::uint32_t block_rows = (t.height + 3u) / 4u;
        t.bytes = blocks_per_row * block_rows * block_bytes;
    } else {
        const std::uint32_t bits = bits_for[std::min<std::uint32_t>(t.format, 10u)];
        const std::uint32_t rows = t.swizzled ? (t.height + 7u) & ~7u : t.height;
        t.bytes = std::max(t.stride, t.width) * rows * bits / 8u;
    }
    return t;
}

void Ge::decode_texture(std::uint32_t *out) const {
    const TextureInfo t = texture_info();
    if (t.width == 0u || t.height == 0u) return;

    // Compute the exact maximum byte span touched by the fast pointer path so small DXT,
    // narrow swizzled, and 1x1 CLUT4 textures can never over-read past guest RAM/EDRAM.
    std::uint32_t required_bytes = 0u;
    bool fast_supported = (t.format <= 5u || (t.format >= 8u && t.format <= 10u));
    if (fast_supported) {
        if (t.format >= 8u) {
            const std::uint32_t block_bytes = t.format == 8u ? 8u : 16u;
            const std::uint32_t blocks_per_row = std::max(1u, t.stride / 4u);
            const std::uint32_t max_block = ((t.height - 1u) / 4u) * blocks_per_row + (t.width - 1u) / 4u;
            required_bytes = (max_block + 1u) * block_bytes;
        } else {
            static constexpr std::uint32_t bits_for[6] = {16, 16, 16, 32, 4, 8};
            const std::uint32_t bits = bits_for[t.format];
            const std::uint32_t row_bytes = t.stride * bits / 8u;
            const std::uint32_t width_bytes = (t.width * bits + 7u) / 8u;
            if (!t.swizzled) {
                required_bytes = (t.height - 1u) * row_bytes + width_bytes;
            } else {
                const std::uint32_t blocks_per_row = std::max(1u, row_bytes / 16u);
                const std::uint32_t max_tile = ((t.height - 1u) >> 3u) * blocks_per_row + ((width_bytes - 1u) >> 4u);
                required_bytes = (max_tile + 1u) * 128u;
            }
        }
    }
    const std::uint8_t *src = fast_supported ? host(t.address, required_bytes) : nullptr;
    if (src == nullptr) {
        for (std::uint32_t y = 0; y < t.height; ++y) {
            for (std::uint32_t x = 0; x < t.width; ++x) {
                out[y * t.width + x] = fetch_texel(0, static_cast<int>(x), static_cast<int>(y));
            }
        }
        return;
    }

    // DXT1/3/5: decode each 4x4 block once instead of 16 times per block.
    if (t.format >= 8u && t.format <= 10u) {
        const std::uint32_t block_bytes = t.format == 8u ? 8u : 16u;
        const std::uint32_t blocks_per_row = std::max(1u, t.stride / 4u);
        for (std::uint32_t by = 0; by < t.height; by += 4u) {
            const std::uint32_t row_blocks = (by / 4u) * blocks_per_row;
            for (std::uint32_t bx = 0; bx < t.width; bx += 4u) {
                const std::uint8_t *blk = src + (row_blocks + bx / 4u) * block_bytes;
                const std::uint8_t *cblk = blk + (t.format == 8u ? 0u : 8u);
                std::uint32_t lines = 0;
                std::uint16_t c0 = 0, c1 = 0;
                std::memcpy(&lines, cblk, 4);
                std::memcpy(&c0, cblk + 4, 2);
                std::memcpy(&c1, cblk + 6, 2);
                const std::uint32_t rgba0 = decode16(c0, 0);
                const std::uint32_t rgba1 = decode16(c1, 0);
                const std::uint32_t r0 = rgba0 & 0xFFu, g0 = (rgba0 >> 8u) & 0xFFu, b0 = (rgba0 >> 16u) & 0xFFu;
                const std::uint32_t r1 = rgba1 & 0xFFu, g1 = (rgba1 >> 8u) & 0xFFu, b1 = (rgba1 >> 16u) & 0xFFu;
                std::uint32_t pal[4];
                pal[0] = (rgba0 & 0x00FFFFFFu) | 0xFF000000u;
                pal[1] = (rgba1 & 0x00FFFFFFu) | 0xFF000000u;
                if (c0 > c1 || t.format != 8u) {
                    pal[2] = ((2u * r0 + r1 + 1u) / 3u) | (((2u * g0 + g1 + 1u) / 3u) << 8u) |
                             (((2u * b0 + b1 + 1u) / 3u) << 16u) | 0xFF000000u;
                    pal[3] = ((r0 + 2u * r1 + 1u) / 3u) | (((g0 + 2u * g1 + 1u) / 3u) << 8u) |
                             (((b0 + 2u * b1 + 1u) / 3u) << 16u) | 0xFF000000u;
                } else {
                    pal[2] = ((r0 + r1) >> 1u) | (((g0 + g1) >> 1u) << 8u) |
                             (((b0 + b1) >> 1u) << 16u) | 0xFF000000u;
                    pal[3] = 0u;
                }
                std::uint64_t a_bits = 0;
                std::uint32_t a_pal[8]{};
                if (t.format == 10u) {
                    const std::uint32_t a0 = blk[6], a1 = blk[7];
                    std::uint32_t lo = 0;
                    std::uint16_t hi = 0;
                    std::memcpy(&lo, blk, 4);
                    std::memcpy(&hi, blk + 4, 2);
                    a_bits = lo | (static_cast<std::uint64_t>(hi) << 32u);
                    a_pal[0] = a0;
                    a_pal[1] = a1;
                    if (a0 > a1) {
                        for (std::uint32_t k = 2u; k < 8u; ++k) a_pal[k] = ((8u - k) * a0 + (k - 1u) * a1) / 7u;
                    } else {
                        for (std::uint32_t k = 2u; k < 6u; ++k) a_pal[k] = ((6u - k) * a0 + (k - 1u) * a1) / 5u;
                        a_pal[6] = 0u;
                        a_pal[7] = 255u;
                    }
                }
                const std::uint32_t h_lim = std::min(4u, t.height - by);
                const std::uint32_t w_lim = std::min(4u, t.width - bx);
                for (std::uint32_t py = 0; py < h_lim; ++py) {
                    std::uint16_t a_row = 0;
                    if (t.format == 9u) std::memcpy(&a_row, blk + py * 2u, 2);
                    std::uint32_t *dst_row = out + (by + py) * t.width + bx;
                    for (std::uint32_t px = 0; px < w_lim; ++px) {
                        const std::uint32_t bit_idx = py * 4u + px;
                        std::uint32_t px_out = pal[(lines >> (bit_idx * 2u)) & 3u];
                        if (t.format == 9u) {
                            const std::uint32_t a4 = (a_row >> (px * 4u)) & 0xFu;
                            px_out = (px_out & 0x00FFFFFFu) | (expand4(a4) << 24u);
                        } else if (t.format == 10u) {
                            const std::uint32_t code = static_cast<std::uint32_t>(a_bits >> (bit_idx * 3u)) & 7u;
                            px_out = (px_out & 0x00FFFFFFu) | (a_pal[code] << 24u);
                        }
                        dst_row[px] = px_out;
                    }
                }
            }
        }
        return;
    }

    static constexpr std::uint32_t bits_for[6] = {16, 16, 16, 32, 4, 8};
    const std::uint32_t row_bytes = t.stride * bits_for[t.format] / 8u;
    const std::uint32_t blocks_per_row = std::max(1u, row_bytes / 16u);

    if (t.format == 4u || t.format == 5u) {
        // Pre-decode active CLUT once (16 entries for CLUT4, 256 for CLUT8).
        std::uint32_t lut[256];
        const std::uint32_t n_entries = (t.format == 4u) ? 16u : 256u;
        for (std::uint32_t i = 0; i < n_entries; ++i) lut[i] = clut_lookup(i);

        if (t.format == 4u) {
            if (!t.swizzled) {
                for (std::uint32_t y = 0; y < t.height; ++y) {
                    const std::uint8_t *row = src + y * row_bytes;
                    std::uint32_t *dst = out + y * t.width;
                    for (std::uint32_t x = 0; x + 1u < t.width; x += 2u) {
                        const std::uint8_t b = row[x >> 1u];
                        dst[x] = lut[b & 0xFu];
                        dst[x + 1u] = lut[b >> 4u];
                    }
                    if (t.width & 1u) dst[t.width - 1u] = lut[row[(t.width - 1u) >> 1u] & 0xFu];
                }
            } else {
                for (std::uint32_t y = 0; y < t.height; ++y) {
                    const std::uint32_t block_row = (y >> 3u) * blocks_per_row;
                    const std::uint32_t in_block_y = (y & 7u) * 16u;
                    std::uint32_t *dst = out + y * t.width;
                    for (std::uint32_t xb = 0; xb * 2u < t.width; ++xb) {
                        const std::uint8_t b = src[(block_row + (xb >> 4u)) * 128u + in_block_y + (xb & 15u)];
                        const std::uint32_t x = xb * 2u;
                        dst[x] = lut[b & 0xFu];
                        if (x + 1u < t.width) dst[x + 1u] = lut[b >> 4u];
                    }
                }
            }
        } else {
            if (!t.swizzled) {
                for (std::uint32_t y = 0; y < t.height; ++y) {
                    const std::uint8_t *row = src + y * row_bytes;
                    std::uint32_t *dst = out + y * t.width;
                    for (std::uint32_t x = 0; x < t.width; ++x) dst[x] = lut[row[x]];
                }
            } else {
                for (std::uint32_t y = 0; y < t.height; ++y) {
                    const std::uint32_t block_row = (y >> 3u) * blocks_per_row;
                    const std::uint32_t in_block_y = (y & 7u) * 16u;
                    std::uint32_t *dst = out + y * t.width;
                    for (std::uint32_t x = 0; x < t.width; ++x) {
                        dst[x] = lut[src[(block_row + (x >> 4u)) * 128u + in_block_y + (x & 15u)]];
                    }
                }
            }
        }
        return;
    }

    if (t.format == 3u) {
        if (!t.swizzled) {
            for (std::uint32_t y = 0; y < t.height; ++y) {
                std::memcpy(out + y * t.width, src + y * row_bytes, t.width * 4u);
            }
        } else {
            for (std::uint32_t y = 0; y < t.height; ++y) {
                const std::uint32_t block_row = (y >> 3u) * blocks_per_row;
                const std::uint32_t in_block_y = (y & 7u) * 16u;
                std::uint32_t *dst = out + y * t.width;
                for (std::uint32_t x = 0; x < t.width; ++x) {
                    const std::uint32_t xb = x * 4u;
                    std::memcpy(dst + x, src + (block_row + (xb >> 4u)) * 128u + in_block_y + (xb & 15u), 4);
                }
            }
        }
        return;
    }

    // Direct 16-bit formats (0: RGB565, 1: ABGR5551, 2: ABGR4444).
    if (!t.swizzled) {
        for (std::uint32_t y = 0; y < t.height; ++y) {
            const std::uint8_t *row = src + y * row_bytes;
            std::uint32_t *dst = out + y * t.width;
            for (std::uint32_t x = 0; x < t.width; ++x) {
                std::uint16_t p = 0;
                std::memcpy(&p, row + x * 2u, 2);
                dst[x] = decode16(p, t.format);
            }
        }
    } else {
        for (std::uint32_t y = 0; y < t.height; ++y) {
            const std::uint32_t block_row = (y >> 3u) * blocks_per_row;
            const std::uint32_t in_block_y = (y & 7u) * 16u;
            std::uint32_t *dst = out + y * t.width;
            for (std::uint32_t x = 0; x < t.width; ++x) {
                const std::uint32_t xb = x * 2u;
                std::uint16_t p = 0;
                std::memcpy(&p, src + (block_row + (xb >> 4u)) * 128u + in_block_y + (xb & 15u), 2);
                dst[x] = decode16(p, t.format);
            }
        }
    }
}

std::uint64_t Ge::texture_hash() const {
    const TextureInfo t = texture_info();
    const std::uint64_t meta[3] = {
        t.address,
        (static_cast<std::uint64_t>(t.format) << 32u) | (static_cast<std::uint64_t>(t.width) << 16u) | t.height,
        static_cast<std::uint64_t>(t.stride) | (t.swizzled ? 0x10000ull : 0ull),
    };
    std::uint64_t h = XXH3_64bits(meta, sizeof(meta));
    if (const std::uint8_t *p = host(t.address, t.bytes)) {
        h = XXH3_64bits_withSeed(p, t.bytes, h);
    }
    if (t.format >= 4u && t.format <= 7u) {
        const std::uint32_t cf = regs_[kClutFormat];
        h = XXH3_64bits_withSeed(&cf, sizeof(cf), h);
        if (t.format == 4u) {
            // CLUT4 only reads 16 entries from the active palette slice.
            const std::uint32_t fmt = cf & 3u;
            const std::uint32_t start = ((cf >> 16u) & 0x1Fu) * 16u;
            const std::uint32_t word_start = (fmt == 3u) ? (start & 0xFFu) : ((start >> 1u) & 0xFFu);
            const std::uint32_t word_count = (fmt == 3u) ? 16u : 8u;
            std::uint32_t slice[16];
            for (std::uint32_t k = 0; k < word_count; ++k) {
                slice[k] = clut_[(word_start + k) & 0xFFu];
            }
            h = XXH3_64bits_withSeed(slice, word_count * sizeof(std::uint32_t), h);
        } else {
            h = XXH3_64bits_withSeed(clut_.data(), sizeof(clut_), h);
        }
    }
    return h;
}

} // namespace mhf::psp::gpu
