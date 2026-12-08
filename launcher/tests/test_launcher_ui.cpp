// The native launcher's drawing, without a window: what it draws must match the web launcher's CSS.

#include "background.hpp"
#include "check.hpp"

#include <cmath>
#include <cstdint>

namespace {

using mhf::launcher::ui::Background;
using mhf::launcher::ui::drift_at;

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

} // namespace

int main() {
    test_drift();
    test_aurora();
    return mhf::test::finish("launcher_ui");
}
