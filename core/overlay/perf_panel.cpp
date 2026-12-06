#include "overlay/perf_panel.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>

namespace mhf::overlay {

namespace {

// Steam's colours (sampled from its monitor), at full contrast/saturation.
constexpr Color kRed{0.88f, 0.38f, 0.38f};    // the first rate's label
constexpr Color kYellow{0.85f, 0.85f, 0.38f}; // CPU
constexpr Color kGreen{0.09f, 0.66f, 0.22f};  // GPU
constexpr Color kPurple{0.63f, 0.44f, 0.91f}; // RAM
constexpr Color kBlue{0.36f, 0.66f, 0.92f};   // the battery
constexpr Color kValue{0.72f, 0.72f, 0.72f};
constexpr Color kMinMax{0.63f, 0.63f, 0.63f};
constexpr Color kUnit{0.60f, 0.60f, 0.63f};
constexpr Color kSeparator{0.36f, 0.36f, 0.36f};

// Logical units: 1080 lines tall at scale 1.
constexpr float kBar = 22.0f, kSize = 17.5f, kSmallSize = 11.5f, kPad = 4.0f; // bar height, text sizes, padding
constexpr float kWord = 5.0f, kWide = 13.0f, kTight = 3.0f; // gaps: after a label, between values, around a "|"
constexpr float kCap = 0.56f; // Selawik's cap height, of the text size

std::string fixed(double value, int decimals) {
    char text[32];
    std::snprintf(text, sizeof text, "%.*f", decimals, value);
    return text;
}

std::string gib(std::uint64_t bytes) { return fixed(static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0), 1); }

// One piece of text on the line, after `gap` units of space.
struct Piece {
    std::string text;
    Color color{};
    float size = kSize;
    bool bold = false;
    bool raised = false; // a unit, its top level with the numbers'
    float gap = 0.0f;
    float width = 0.0f;
};

class Line {
public:
    explicit Line(Painter &p, float saturation) : p_(p), saturation_(saturation) {}

    void label(const std::string &t, Color c) { add({t, c, kSize, true, false, pieces_.empty() ? 0.0f : kTight}); }
    void value(const std::string &t, Color c = kValue, float gap = kWord) { add({t, c, kSize, false, false, gap}); }
    void unit(const std::string &t) { add({t, kUnit, kSmallSize, true, true, 2.0f}); }
    void separator() { add({"|", kSeparator, kSize, false, false, kTight}); }
    // A statistic's name ("AVG"), small and grey like a unit, before its value.
    void tag(const std::string &t) { add({t, kUnit, kSmallSize, true, true, kWide}); }

    [[nodiscard]] float width() const {
        float w = kPad * 2.0f;
        for (const Piece &piece : pieces_) w += piece.gap + piece.width;
        return w;
    }
    [[nodiscard]] const std::vector<Piece> &pieces() const { return pieces_; }

    // The colour at the player's contrast/saturation: toward its own grey, and darker.
    [[nodiscard]] Color tone(Color c) const {
        const float grey = 0.299f * c.r + 0.587f * c.g + 0.114f * c.b;
        const float bright = 0.6f + 0.4f * saturation_;
        const auto mix = [&](float v) { return (grey + (v - grey) * saturation_) * bright; };
        return {mix(c.r), mix(c.g), mix(c.b)};
    }

private:
    void add(Piece piece) {
        piece.width = p_.measure(piece.text, piece.size, piece.bold);
        pieces_.push_back(std::move(piece));
    }

    Painter &p_;
    float saturation_;
    std::vector<Piece> pieces_;
};

void temperature(Line &line, const std::optional<double> &celsius) {
    if (!celsius) return;
    line.value(fixed(*celsius, 0), kValue, kWide);
    line.value("\xC2\xB0" "C", kValue, 0.5f);
}

void watts(Line &line, const std::optional<double> &w) {
    if (!w) return;
    line.value(fixed(*w, *w < 10.0 ? 1 : 0), kValue, kWide);
    line.unit("W");
}

// "BAT 72% 11.8W 1:52h" on battery; "BAT 38% CHG 0:45h" while charging, "AC" when plugged in and held.
void battery(Line &line, const perf::SystemReadings::Battery &b, bool full) {
    line.separator();
    line.label("BAT", kBlue);
    line.value(fixed(b.percent, 0) + "%");
    if (b.plugged) line.tag(b.charging ? "CHG" : "AC");
    if (full && !b.plugged) watts(line, b.watts);
    if (b.minutes && *b.minutes < 100.0 * 60.0) {
        const int minutes = static_cast<int>(*b.minutes + 0.5);
        char text[16];
        std::snprintf(text, sizeof text, "%d:%02d", minutes / 60, minutes % 60);
        line.value(text, kValue, b.plugged ? kTight : kWide);
        line.unit("h");
    }
}

void memory(Line &line, const std::optional<std::uint64_t> &used, const std::optional<std::uint64_t> &total, float gap) {
    if (!used) return;
    line.value(total ? gib(*used) + "/" + gib(*total) : gib(*used), kValue, gap);
    line.unit("GB");
}

void build(Line &line, const PerfSnapshot &s, const PerfStyle &style) {
    const perf::FrameSummary &f = s.frames;
    if (style.level == PerfLevel::single) {
        line.value(fixed(f.generated ? f.presented_fps : f.real_fps, 0), kValue, 0.0f);
        return;
    }
    if (!s.upscaler.empty()) {
        line.label(s.upscaler, kValue);
        line.separator();
    }
    if (f.generated) {
        line.label("FG", kRed);
        line.value(fixed(f.presented_fps, 0));
        line.separator();
    }
    line.label("FPS", f.generated ? kValue : kRed);
    line.value(fixed(f.real_fps, 0));
    for (const auto &[name, rate] : {std::pair{"AVG", f.avg_fps}, std::pair{"MAX", f.max_fps}, std::pair{"1%", f.low_fps}}) {
        if (!rate) continue;
        line.tag(name);
        line.value(fixed(*rate, 0), kMinMax, kTight);
    }
    if (f.frame_ms) {
        line.value(fixed(*f.frame_ms, 1), kMinMax, kWide);
        line.unit("ms");
    }
    if (style.level == PerfLevel::details) return;

    const perf::SystemReadings &r = s.system;
    const bool full = style.level == PerfLevel::full;
    const auto percent = [](const std::optional<double> &v) { return v ? fixed(*v, 0) + "%" : "N/A"; };
    line.separator();
    line.label("CPU", kYellow);
    line.value(percent(r.cpu_percent) + (full && r.cpu_peak_percent ? "/\xE2\x86\x91" + percent(r.cpu_peak_percent) : ""));
    if (full) {
        temperature(line, r.cpu_celsius);
        watts(line, r.cpu_watts);
        if (r.cpu_ghz) {
            line.value(fixed(*r.cpu_ghz, 2) + (r.cpu_peak_ghz ? "/\xE2\x86\x91" + fixed(*r.cpu_peak_ghz, 2) : ""), kValue, kWide);
            line.unit("GHz");
        }
    }
    line.separator();
    line.label("GPU", kGreen);
    line.value(percent(r.gpu_percent));
    if (full) {
        temperature(line, r.gpu_celsius);
        watts(line, r.gpu_watts);
        memory(line, r.vram_used, r.vram_total, kWide);
        line.separator();
        line.label("RAM", kPurple);
        memory(line, r.ram_used, r.ram_total, kWord);
    }
    if (r.battery) battery(line, *r.battery, full);
}

} // namespace

PerfPanel::PerfPanel(const std::filesystem::path &font_directory)
    : painter_(font_directory, {.regular = "selawk.ttf", .bold = "selawkb.ttf"}) {}

bool PerfPanel::draw(const PerfSnapshot &s, const PerfStyle &style, std::vector<std::uint32_t> &pixels, int &width,
                     int &height) {
    if (!painter_.font_ok()) return false;
    const float saturation = std::clamp(style.saturation, 0.0f, 1.0f);
    Line line(painter_, saturation);
    build(line, s, style);
    const float w = line.width();
    width = static_cast<int>(std::ceil(w * style.scale));
    height = static_cast<int>(std::ceil(kBar * style.scale));
    painter_.begin(pixels, width, height, style.scale);
    painter_.rect(0.0f, 0.0f, w, kBar, kBlack, std::clamp(style.opacity, 0.0f, 1.0f));
    const float baseline = (kBar + kSize * kCap) * 0.5f;
    float x = kPad;
    for (const Piece &piece : line.pieces()) {
        x += piece.gap;
        const float y = piece.raised ? baseline - (kSize - piece.size) * kCap : baseline;
        const Color c = piece.text == "N/A" ? kMinMax : line.tone(piece.color);
        painter_.text(x, y, piece.text, piece.size, c, 1.0f, piece.bold);
        x += piece.width;
    }
    painter_.end();
    return true;
}

} // namespace mhf::overlay
