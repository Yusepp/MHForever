// The native launcher's drawing, without a window: what it draws must match the web launcher's CSS.

#include "anim.hpp"
#include "background.hpp"
#include "canvas.hpp"
#include "check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace {

using mhf::launcher::ui::Background;
using mhf::launcher::ui::drift_at;
namespace ui = mhf::launcher::ui;

bool near(float a, float b) { return std::fabs(a - b) < 1e-3f; }

// @keyframes drift: still at 0 s, the 50 % keyframe at 11 s, the last at 22 s, then backwards (alternate).
void test_drift() {
    const auto d0 = drift_at(0.0), d11 = drift_at(11.0), d22 = drift_at(22.0), d33 = drift_at(33.0), d44 = drift_at(44.0);
    MHF_CHECK(near(d0.dx, 0.0f) && near(d0.dy, 0.0f) && near(d0.scale, 1.0f));
    MHF_CHECK(near(d11.dx, -0.03f) && near(d11.dy, 0.02f) && near(d11.scale, 1.06f));
    MHF_CHECK(near(d22.dx, 0.02f) && near(d22.dy, -0.02f) && near(d22.scale, 1.02f));
    MHF_CHECK(near(d33.dx, d11.dx) && near(d33.scale, d11.scale));
    MHF_CHECK(near(d44.dx, 0.0f) && near(d44.scale, 1.0f));
    // ease-in-out: slow at the ends, so a quarter of the way in time is less than a quarter of the way.
    MHF_CHECK(drift_at(2.75).dx > -0.0075f && drift_at(2.75).dx < 0.0f);
}

// The first glow at its centre: rgba(242, 165, 65, 0.2), premultiplied; and nothing far from every glow.
void test_aurora() {
    constexpr int w = 100, h = 100;
    const auto px = Background::aurora_pixels(w, h);
    const std::uint32_t centre = px[static_cast<std::size_t>(25 * w + 20)]; // the pixel at 20 %, 25 %
    MHF_CHECK((centre >> 24u) >= 49u && (centre >> 24u) <= 51u);
    MHF_CHECK((centre & 0xFFu) >= 47u && (centre & 0xFFu) <= 49u); // 242 * 0.2 ~ 48
    MHF_CHECK(px[static_cast<std::size_t>(50 * w + 50)] == 0u);  // the middle is clear
}

std::uint32_t at(const std::vector<std::uint32_t> &px, int w, int x, int y) {
    return px[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)];
}
unsigned channel(std::uint32_t p, int c) { return (p >> (8 * c)) & 0xFFu; }

ui::Canvas make_canvas() {
    const std::filesystem::path fonts = MHF_FONTS_DIR;
    return ui::Canvas({fonts / "sora", fonts / "manrope", fonts / "liberation-sans"});
}

// Boxes: a square fill covers whole pixels exactly, a rounded corner partly, a border leaves the inside alone.
void test_shapes() {
    ui::Canvas canvas = make_canvas();
    std::vector<std::uint32_t> px;
    canvas.begin(px, 20, 20, 1.0f);
    canvas.fill({1, 1, 2, 2}, 0, ui::hex(0xff0000));
    MHF_CHECK(at(px, 20, 1, 1) == 0xFF0000FFu && at(px, 20, 2, 2) == 0xFF0000FFu);
    MHF_CHECK(at(px, 20, 0, 0) == 0u && at(px, 20, 3, 3) == 0u);
    canvas.fill({4, 4, 12, 12}, 4, ui::hex(0xffffff));
    const unsigned corner = channel(at(px, 20, 4, 4), 3), edge = channel(at(px, 20, 10, 4), 3);
    MHF_CHECK(corner < 40u && edge == 255u && channel(at(px, 20, 10, 10), 3) == 255u);
    canvas.begin(px, 20, 20, 1.0f);
    canvas.stroke({2, 2, 16, 16}, 4, 1, ui::hex(0x00ff00, 0.5f));
    MHF_CHECK(channel(at(px, 20, 10, 2), 3) == 128u && channel(at(px, 20, 10, 2), 1) == 128u); // premultiplied
    MHF_CHECK(at(px, 20, 10, 10) == 0u && at(px, 20, 10, 3) == 0u);
    // At twice the scale, the same box covers twice the pixels.
    canvas.begin(px, 20, 20, 2.0f);
    canvas.fill({1, 1, 2, 2}, 0, ui::hex(0x0000ff));
    MHF_CHECK(at(px, 20, 2, 2) == 0xFFFF0000u && at(px, 20, 5, 5) == 0xFFFF0000u && at(px, 20, 6, 6) == 0u);
}

// CSS gradients: linear 180deg runs top to bottom; a radial one is its first stop at its centre.
void test_gradients() {
    ui::Canvas canvas = make_canvas();
    std::vector<std::uint32_t> px;
    canvas.begin(px, 10, 100, 1.0f);
    canvas.fill({0, 0, 10, 100}, 0, ui::Paint::linear(180, {{ui::hex(0x000000), 0}, {ui::hex(0xffffff), 1}}));
    MHF_CHECK(channel(at(px, 10, 5, 0), 0) <= 3u && channel(at(px, 10, 5, 99), 0) >= 252u);
    MHF_CHECK(channel(at(px, 10, 5, 50), 0) >= 125u && channel(at(px, 10, 5, 50), 0) <= 131u);
    canvas.fill({0, 0, 10, 100}, 0, ui::Paint::linear(90, {{ui::hex(0xff0000), 0}, {ui::hex(0x0000ff), 1}}));
    MHF_CHECK(channel(at(px, 10, 0, 50), 0) > 200u && channel(at(px, 10, 9, 50), 2) > 200u);
    canvas.begin(px, 100, 100, 1.0f);
    canvas.fill({0, 0, 100, 100}, 0,
                ui::Paint::radial(0.2f, 0.3f, 0.4f, 0.4f, {{ui::hex(0xffffff, 1.0f), 0}, {ui::hex(0xffffff, 0.0f), 0.7f}}));
    MHF_CHECK(channel(at(px, 100, 20, 30), 3) >= 240u && at(px, 100, 90, 90) == 0u);
}

// box-shadow: blurred outside the box, never under it; an inset one is an edge inside it.
void test_shadows() {
    ui::Canvas canvas = make_canvas();
    std::vector<std::uint32_t> px;
    canvas.begin(px, 60, 60, 1.0f);
    canvas.shadow({20, 20, 20, 20}, 4, {0, 10, 10, 0, ui::hex(0x000000, 1.0f)});
    MHF_CHECK(at(px, 60, 30, 30) == 0u);                 // under the box
    MHF_CHECK(channel(at(px, 60, 30, 42), 3) > 100u);     // below it, where it is cast
    MHF_CHECK(channel(at(px, 60, 30, 17), 3) < channel(at(px, 60, 30, 42), 3));
    MHF_CHECK(at(px, 60, 30, 2) == 0u);                   // beyond three sigmas
    canvas.begin(px, 60, 60, 1.0f);
    canvas.inset_shadow({10, 10, 40, 40}, 8, {0, 1, 0, 0, ui::hex(0xffffff, 1.0f)});
    MHF_CHECK(channel(at(px, 60, 30, 10), 3) == 255u && at(px, 60, 30, 11) == 0u && at(px, 60, 30, 30) == 0u);
}

// Clips: a rounded one cuts the corners off what is drawn inside it, and popping it lifts it.
void test_clips() {
    ui::Canvas canvas = make_canvas();
    std::vector<std::uint32_t> px;
    canvas.begin(px, 40, 40, 1.0f);
    canvas.push_clip({0, 0, 40, 40}, 12);
    canvas.push_clip({0, 0, 30, 40});
    canvas.fill({0, 0, 40, 40}, 0, ui::hex(0xffffff));
    MHF_CHECK(at(px, 40, 0, 0) == 0u && channel(at(px, 40, 20, 20), 3) == 255u && at(px, 40, 35, 20) == 0u);
    canvas.pop_clip();
    canvas.pop_clip();
    canvas.fill({0, 0, 2, 2}, 0, ui::hex(0xffffff));
    MHF_CHECK(channel(at(px, 40, 0, 0), 3) == 255u);
    // An image grown into a box keeps its colours.
    const std::vector<std::uint32_t> image(4, 0xFF00FF00u);
    canvas.image({10, 10, 8, 8}, image.data(), 2, 2);
    MHF_CHECK(at(px, 40, 14, 14) == 0xFF00FF00u);
}

// Text: Sora and Manrope by weight (500 in Sora is its 400), kerning, letter spacing, ellipsis and wrapping.
void test_text() {
    ui::Canvas canvas = make_canvas();
    MHF_CHECK(canvas.fonts_ok());
    const ui::Font sora{ui::Family::Display, 400, 20};
    ui::Font sora500 = sora, sora800 = sora, tracked = sora;
    sora500.weight = 500;
    sora800.weight = 800;
    tracked.tracking = 2;
    MHF_CHECK(canvas.measure("Hunter", sora) == canvas.measure("Hunter", sora500));
    MHF_CHECK(canvas.measure("Hunter", sora800) > canvas.measure("Hunter", sora));
    MHF_CHECK(std::fabs(canvas.measure("Hunter", tracked) - canvas.measure("Hunter", sora) - 12.0f) < 1e-3f);
    MHF_CHECK(canvas.measure("AV", sora) < canvas.measure("A", sora) + canvas.measure("V", sora)); // GPOS kerning
    const ui::LineMetrics m = canvas.metrics(sora);
    MHF_CHECK(m.ascent > 10 && m.descent > 0 && m.ascent < 30);
    const std::string fitted = canvas.fit("A rather long title for the box", sora, 120);
    MHF_CHECK(fitted.ends_with("\xE2\x80\xA6") && canvas.measure(fitted, sora) <= 120.0f);
    const auto lines = canvas.wrap("One two three four five six", sora, 100);
    MHF_CHECK(lines.size() >= 2);
    for (const auto &line : lines) MHF_CHECK(canvas.measure(line, sora) <= 100.0f);
    std::vector<std::uint32_t> px;
    canvas.begin(px, 100, 40, 1.0f);
    const float w = canvas.text(4, 28, "Hunter", sora, ui::hex(0xffffff));
    MHF_CHECK(std::fabs(w - canvas.measure("Hunter", sora)) < 0.01f);
    int lit = 0;
    for (std::uint32_t p : px) lit += p != 0u;
    MHF_CHECK(lit > 50);
    MHF_CHECK(ui::upper("Room 3: ok") == "ROOM 3: OK");
}


// Motion: CSS curves end where they should and overshoot where --spring does; springs settle, keep their velocity
// when retargeted, and reduce motion jumps.
void test_anim() {
    MHF_CHECK(ui::kEase(0.0f) == 0.0f && ui::kEase(1.0f) == 1.0f);
    MHF_CHECK(std::fabs(ui::kLinear(0.3f) - 0.3f) < 1e-4f);
    MHF_CHECK(std::fabs(ui::kEaseInOut(0.5f) - 0.5f) < 1e-3f);
    MHF_CHECK(ui::kEase(0.5f) > 0.85f); // fast out, long settle
    float peak = 0.0f;
    for (int i = 0; i <= 100; ++i) peak = std::max(peak, ui::kSpringCurve(static_cast<float>(i) / 100.0f));
    MHF_CHECK(peak > 1.05f && peak < 1.15f);

    ui::Tween fade(0.0f, 0.2, ui::kLinear);
    fade.set(1.0f, 10.0);
    MHF_CHECK(std::fabs(fade.value(10.1) - 0.5f) < 1e-3f && fade.moving(10.1) && !fade.moving(10.3) && fade.value(10.3) == 1.0f);
    fade.set(0.0f, 10.1); // from where it is
    MHF_CHECK(std::fabs(fade.value(10.1) - 0.5f) < 1e-3f && std::fabs(fade.value(10.2) - 0.25f) < 1e-3f);

    // App.tsx's badge: stiffness 260, damping 15 overshoots, then rests on the target.
    ui::Spring badge(0.4f, 260, 15);
    badge.set(1.0f, 0.0);
    float top = 0.0f;
    for (int i = 0; i < 200; ++i) top = std::max(top, badge.value(i / 100.0));
    MHF_CHECK(top > 1.05f && badge.moving(0.1) && !badge.moving(5.0) && badge.value(5.0) == 1.0f);
    // The rail's pill (420, 32) retargeted mid-way keeps moving the way it was going.
    ui::Spring pill(0.0f, 420, 32);
    pill.set(100.0f, 0.0);
    const float v = pill.velocity(0.05), x = pill.value(0.05);
    pill.set(0.0f, 0.05);
    MHF_CHECK(std::fabs(pill.value(0.05) - x) < 1e-3f && std::fabs(pill.velocity(0.05) - v) < 1.0f && v > 0.0f);
    MHF_CHECK(pill.value(0.06) > x); // still going up for a moment

    ui::set_reduced_motion(true);
    ui::Spring jump(0.0f, 300, 34);
    jump.set(5.0f, 0.0);
    MHF_CHECK(jump.value(0.0) == 5.0f && !jump.moving(0.0));
    ui::set_reduced_motion(false);
}

} // namespace

int main() {
    test_drift();
    test_aurora();
    test_shapes();
    test_gradients();
    test_shadows();
    test_clips();
    test_text();
    test_anim();
    return mhf::test::finish("launcher_ui");
}
