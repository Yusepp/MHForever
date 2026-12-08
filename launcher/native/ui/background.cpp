#include "background.hpp"

#include <algorithm>
#include <cmath>

namespace mhf::launcher::ui {
namespace {

constexpr std::uint8_t kGround[3] = {0x0b, 0x0c, 0x10}; // --ground

// One `radial-gradient(RX% RY% at CX% CY%, rgba(r, g, b, a), transparent 70%)`.
struct Glow {
    float rx, ry, cx, cy;
    float r, g, b, a;
};
// First is on top, as CSS layers backgrounds.
constexpr Glow kGlows[] = {
    {0.40f, 0.35f, 0.20f, 0.25f, 242, 165, 65, 0.20f},
    {0.35f, 0.30f, 0.85f, 0.15f, 201, 90, 60, 0.16f},
    {0.45f, 0.40f, 0.60f, 0.95f, 90, 70, 160, 0.14f},
};
constexpr float kGlowEnd = 0.70f; // `transparent 70%`
constexpr double kDriftSeconds = 22.0;

// CSS `ease-in-out`: cubic-bezier(0.42, 0, 0.58, 1), solved for x by Newton's method.
float ease_in_out(float x) noexcept {
    float t = x;
    for (int i = 0; i < 8; ++i) {
        const float bx = 3.0f * (1 - t) * (1 - t) * t * 0.42f + 3.0f * (1 - t) * t * t * 0.58f + t * t * t;
        const float dx = 3.0f * (1 - t) * (1 - t) * 0.42f + 6.0f * (1 - t) * t * (0.58f - 0.42f) + 3.0f * t * t * (1 - 0.58f);
        if (std::fabs(dx) < 1e-6f) break;
        t = std::clamp(t - (bx - x) / dx, 0.0f, 1.0f);
    }
    return 3.0f * (1 - t) * t * t + t * t * t; // y of the curve (y1 = 0, y2 = 1)
}

} // namespace

Drift drift_at(double seconds) noexcept {
    // Keyframes 0 %, 50 %, 100 %, with the timing function applied between each pair; `alternate` runs it backwards
    // every second time.
    constexpr Drift k[3] = {{0.0f, 0.0f, 1.0f}, {-0.03f, 0.02f, 1.06f}, {0.02f, -0.02f, 1.02f}};
    double cycle = std::fmod(seconds, 2.0 * kDriftSeconds) / kDriftSeconds;
    if (cycle > 1.0) cycle = 2.0 - cycle;
    const int seg = cycle < 0.5 ? 0 : 1;
    const float f = ease_in_out(static_cast<float>((cycle - 0.5 * seg) * 2.0));
    const Drift &a = k[seg], &b = k[seg + 1];
    return {a.dx + (b.dx - a.dx) * f, a.dy + (b.dy - a.dy) * f, a.scale + (b.scale - a.scale) * f};
}

std::vector<std::uint32_t> Background::aurora_pixels(int width, int height) {
    std::vector<std::uint32_t> px(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(width);
            const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(height);
            // Premultiplied, composed from the bottom layer up.
            float r = 0, g = 0, b = 0, a = 0;
            for (int i = static_cast<int>(std::size(kGlows)) - 1; i >= 0; --i) {
                const Glow &l = kGlows[i];
                const float d = std::hypot((u - l.cx) / l.rx, (v - l.cy) / l.ry) / kGlowEnd;
                if (d >= 1.0f) continue;
                const float la = l.a * (1.0f - d); // premultiplied colour stops: the colour stays, alpha falls
                r = l.r * la + r * (1 - la);
                g = l.g * la + g * (1 - la);
                b = l.b * la + b * (1 - la);
                a = la + a * (1 - la);
            }
            const auto byte = [](float c) { return static_cast<std::uint32_t>(std::clamp(c + 0.5f, 0.0f, 255.0f)); };
            px[static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)] =
                byte(r) | byte(g) << 8u | byte(b) << 16u | byte(a * 255.0f) << 24u;
        }
    }
    return px;
}

void Background::draw(SDL_Renderer *renderer, float density, double seconds) {
    int w = 0, h = 0;
    SDL_GetCurrentRenderOutputSize(renderer, &w, &h);
    SDL_SetRenderDrawColor(renderer, kGround[0], kGround[1], kGround[2], 255);
    SDL_RenderClear(renderer);

    // The aurora's box: `inset: -20%` makes it 1.4 times the window, centred on it.
    const float box_w = static_cast<float>(w) * 1.4f, box_h = static_cast<float>(h) * 1.4f;
    const int aw = std::max(1, static_cast<int>(box_w) / (kDownscale * static_cast<int>(std::max(1.0f, density))));
    const int ah = std::max(1, static_cast<int>(box_h) / (kDownscale * static_cast<int>(std::max(1.0f, density))));
    if (!aurora_ || aw != aurora_w_ || ah != aurora_h_) {
        const auto px = aurora_pixels(aw, ah);
        aurora_.reset(SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, aw, ah));
        if (aurora_) {
            SDL_UpdateTexture(aurora_.get(), nullptr, px.data(), aw * 4);
            SDL_SetTextureBlendMode(aurora_.get(), SDL_BLENDMODE_BLEND_PREMULTIPLIED);
            SDL_SetTextureScaleMode(aurora_.get(), SDL_SCALEMODE_LINEAR);
        }
        aurora_w_ = aw;
        aurora_h_ = ah;
    }
    if (aurora_) {
        const Drift d = drift_at(seconds);
        const float sw = box_w * d.scale, sh = box_h * d.scale; // scaled about its centre
        const SDL_FRect dst{(static_cast<float>(w) - sw) * 0.5f + d.dx * box_w, (static_cast<float>(h) - sh) * 0.5f + d.dy * box_h, sw, sh};
        SDL_RenderTexture(renderer, aurora_.get(), nullptr, &dst);
    }

    // The grain: one dot of radius 0.5 to 0.6 CSS pixels, white at 0.8, in the middle of every 3 x 3 CSS pixel tile,
    // the layer at 6 % opacity.
    if (!grain_ || density != grain_density_) {
        // Browsers evaluate a gradient once at each pixel's centre (no coverage), so at 1x the dot is one whole pixel.
        const int tile = std::max(1, static_cast<int>(std::lround(3.0f * density)));
        std::vector<std::uint32_t> px(static_cast<std::size_t>(tile * tile));
        for (int y = 0; y < tile; ++y) {
            for (int x = 0; x < tile; ++x) {
                const float fx = (static_cast<float>(x) + 0.5f) / density - 1.5f;
                const float fy = (static_cast<float>(y) + 0.5f) / density - 1.5f;
                const float d = std::hypot(fx, fy);
                const float cover = d <= 0.5f ? 1.0f : d >= 0.6f ? 0.0f : (0.6f - d) / 0.1f;
                const float a = 0.8f * 0.06f * cover;
                const auto v = static_cast<std::uint32_t>(std::lround(a * 255.0f));
                px[static_cast<std::size_t>(y * tile + x)] = v | v << 8u | v << 16u | v << 24u; // premultiplied white
            }
        }
        grain_.reset(SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, tile, tile));
        if (grain_) {
            SDL_UpdateTexture(grain_.get(), nullptr, px.data(), tile * 4);
            SDL_SetTextureBlendMode(grain_.get(), SDL_BLENDMODE_BLEND_PREMULTIPLIED);
            SDL_SetTextureScaleMode(grain_.get(), SDL_SCALEMODE_NEAREST);
        }
        grain_density_ = density;
    }
    if (grain_) {
        // Whole tiles past the edge (SDL leaves a partial last tile out); the target clips them.
        const float tile = grain_->w;
        const SDL_FRect all{0, 0, std::ceil(static_cast<float>(w) / tile) * tile, std::ceil(static_cast<float>(h) / tile) * tile};
        SDL_RenderTextureTiled(renderer, grain_.get(), nullptr, 1.0f, &all);
    }
}

} // namespace mhf::launcher::ui
