#include "overlay/perf_panel.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace mhf::overlay {

namespace {

constexpr Color kGreen{0.46f, 0.86f, 0.46f};
constexpr Color kYellow{0.96f, 0.86f, 0.36f};
constexpr Color kBlue{0.45f, 0.70f, 1.0f};
constexpr Color kPurple{0.76f, 0.56f, 0.96f};

// Logical units (Painter): text sizes, row height, padding, gaps and the graphs.
constexpr float kLabelSize = 8.0f, kValueSize = 11.0f, kRow = 14.0f, kPad = 6.0f, kGap = 10.0f;
constexpr float kGraphW = 150.0f, kGraphH = 26.0f, kStripGraphW = 60.0f;
constexpr float kMaxRowW = 640.0f; // a row wraps onto another line past this

struct Cell {
    std::string label, value;
    Color color;
};

std::string fixed(double value, int decimals) {
    char text[32];
    std::snprintf(text, sizeof text, "%.*f", decimals, value);
    return text;
}

std::string gib(std::uint64_t bytes) { return fixed(static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0), 1); }

std::string memory(const std::optional<std::uint64_t> &used, const std::optional<std::uint64_t> &total) {
    if (!used) return "N/A";
    return total ? gib(*used) + " / " + gib(*total) + " GB" : gib(*used) + " GB";
}

std::string number(const std::optional<double> &value, int decimals, const char *unit) {
    return value ? fixed(*value, decimals) + unit : "N/A";
}

std::vector<Cell> cells(const PerfSnapshot &s, PerfLevel level) {
    const perf::FrameSummary &f = s.frames;
    if (level == PerfLevel::fps) {
        std::string fps = fixed(f.real_fps, 0);
        if (s.frame_gen_on) fps += " \xE2\x86\x92 " + fixed(f.display_fps, 0); // real -> shown
        return {{"FPS", fps, kGreen}};
    }
    const bool full = level == PerfLevel::full;
    // Without display reports, the display rate is what was presented, and it says so.
    const char *display = f.display_measured ? "DISPLAY" : "PRESENTED";
    std::vector<Cell> c{{"REAL", fixed(f.real_fps, 0), kGreen}};
    if (s.frame_gen_on) c.push_back({"GENERATED", fixed(f.generated_fps, 0), kAccent});
    c.push_back({display, fixed(f.display_fps, 0), kText});
    if (s.frame_gen_on && f.real_fps > 0.0) c.push_back({"RATIO", fixed(f.display_fps / f.real_fps, 2) + "x", kText});
    c.push_back({"FRAME TIME", fixed(f.real_ms, 2) + " ms", kGreen});
    if (full) c.push_back({std::string(display) + " TIME", fixed(f.display_ms, 2) + " ms", kText});
    c.push_back({"1% LOW", number(f.low1_fps, 0, ""), kGreen});
    if (full) {
        c.push_back({"0.1% LOW", number(f.low01_fps, 0, ""), kGreen});
        c.push_back({"GAME TICK", fixed(f.tick_hz, 0) + " Hz", kText});
        c.push_back({"LATENCY", number(s.latency_ms, 1, " ms"), kText});
    }
    c.push_back({"", s.upscaler + " \xC2\xB7 FG " + s.frame_gen, kText});
    if (full && !s.upscaler_detail.empty()) c.push_back({"", s.upscaler_detail, kDim});
    if (full && s.render_w > 0 && s.output_w > 0)
        c.push_back({"RES", std::to_string(s.render_w) + "x" + std::to_string(s.render_h) + " \xE2\x86\x92 " +
                                std::to_string(s.output_w) + "x" + std::to_string(s.output_h), kText});
    c.push_back({"CPU", number(s.cpu_percent, 0, "%"), kYellow});
    c.push_back({"GPU", number(s.gpu_percent, 0, "%"), kGreen});
    if (full) c.push_back({"GPU TIME", number(s.gpu_ms, 2, " ms"), kGreen});
    c.push_back({s.integrated_gpu ? "GPU MEM" : "VRAM", memory(s.vram_bytes, s.vram_total_bytes), kBlue});
    c.push_back({"RAM", memory(s.ram_bytes, s.ram_total_bytes), kPurple});
    if (full) {
        const char *chip = s.integrated_gpu ? "APU" : "GPU";
        c.push_back({std::string(chip) + " POWER", number(s.gpu_watts, 1, " W"), kGreen});
        c.push_back({std::string(chip) + " TEMP", number(s.gpu_celsius, 0, " \xC2\xB0" "C"), kGreen});
        if (!s.integrated_gpu) c.push_back({"CPU POWER", number(s.cpu_watts, 1, " W"), kYellow});
        c.push_back({"CPU TEMP", number(s.cpu_celsius, 0, " \xC2\xB0" "C"), kYellow});
        if (s.battery_watts) c.push_back({"BATTERY", number(s.battery_watts, 1, " W"), kText});
    }
    return c;
}

// Bars of the largest frame time in each column, against a scale that keeps the refresh line in view; a line marks
// the refresh interval.
void graph(Painter &p, float x, float y, float w, float h, const std::vector<float> &columns, double refresh_ms, Color c) {
    p.rect(x, y, w, h, kBlack, 0.35f);
    if (columns.empty()) return;
    const float peak = *std::ranges::max_element(columns);
    const float top = std::max(peak, refresh_ms > 0.0 ? static_cast<float>(refresh_ms) * 2.0f : 33.3f);
    const float step = w / static_cast<float>(columns.size());
    for (std::size_t i = 0; i < columns.size(); ++i) {
        if (columns[i] <= 0.0f) continue;
        const float bar = std::max(0.5f, std::min(1.0f, columns[i] / top) * h);
        p.rect(x + static_cast<float>(i) * step, y + h - bar, step, bar, c, 0.9f);
    }
    if (refresh_ms > 0.0) p.rect(x, y + h - static_cast<float>(refresh_ms) / top * h, w, 0.5f, kDim, 0.8f);
}

} // namespace

PerfPanel::PerfPanel(const std::filesystem::path &font_directory) : painter_(font_directory) {}

bool PerfPanel::draw(const PerfSnapshot &s, PerfLevel level, bool horizontal, float scale,
                     std::vector<std::uint32_t> &pixels, int &width, int &height) {
    if (level == PerfLevel::off || !painter_.font_ok()) return false;
    const std::vector<Cell> rows = cells(s, level);
    const bool graphs = level == PerfLevel::full && !s.real_graph.empty();
    const auto label_w = [&](const Cell &c) { return c.label.empty() ? 0.0f : painter_.measure(c.label, kLabelSize) + 4.0f; };

    const auto cell_w = [&](const Cell &c) { return label_w(c) + painter_.measure(c.value, kValueSize, true); };
    const auto value_color = [](const Cell &c) { return c.value == "N/A" ? kDim : c.color; };
    const float baseline = kRow - 3.0f;

    if (horizontal) {
        // Lines of cells (and the display graph last), each as wide as fits.
        std::vector<std::size_t> breaks{0};
        float line = 0.0f, w = 0.0f;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const float cw = cell_w(rows[i]);
            if (line > 0.0f && line + kGap + cw > kMaxRowW) {
                breaks.push_back(i);
                w = std::max(w, line);
                line = 0.0f;
            }
            line += (line > 0.0f ? kGap : 0.0f) + cw;
        }
        if (graphs) line += kGap + kStripGraphW;
        w = std::max(w, line) + kPad * 2.0f;
        breaks.push_back(rows.size());
        const float h = kPad * 2.0f + kRow * static_cast<float>(breaks.size() - 1);
        width = static_cast<int>(std::ceil(w * scale));
        height = static_cast<int>(std::ceil(h * scale));
        painter_.begin(pixels, width, height, scale);
        painter_.rrect(0.0f, 0.0f, w, h, 4.0f, kBlack, 0.62f);
        float x = kPad, y = kPad;
        for (std::size_t b = 0; b + 1 < breaks.size(); ++b, y += kRow) {
            x = kPad;
            for (std::size_t i = breaks[b]; i < breaks[b + 1]; ++i) {
                const Cell &c = rows[i];
                if (!c.label.empty()) x += painter_.text(x, y + baseline, c.label, kLabelSize, kDim) + 4.0f;
                x += painter_.text(x, y + baseline, c.value, kValueSize, value_color(c), 1.0f, true) + kGap;
            }
        }
        if (graphs) graph(painter_, x, y - kRow + 1.0f, kStripGraphW, kRow - 2.0f, s.display_graph, s.refresh_ms, kText);
        painter_.end();
        return true;
    }

    float w = 0.0f;
    for (const Cell &c : rows) w = std::max(w, cell_w(c) + (c.label.empty() ? 0.0f : kGap));
    w = std::max(w, graphs ? kGraphW : 0.0f) + kPad * 2.0f;
    const float h = kPad * 2.0f + kRow * static_cast<float>(rows.size()) + (graphs ? 2.0f * (kRow + kGraphH) : 0.0f);
    width = static_cast<int>(std::ceil(w * scale));
    height = static_cast<int>(std::ceil(h * scale));
    painter_.begin(pixels, width, height, scale);
    painter_.rrect(0.0f, 0.0f, w, h, 4.0f, kBlack, 0.62f);
    float y = kPad;
    for (const Cell &c : rows) {
        if (c.label.empty()) {
            painter_.text(kPad, y + baseline, c.value, kValueSize, value_color(c), 1.0f, true);
        } else {
            painter_.text(kPad, y + baseline, c.label, kLabelSize, kDim);
            const float vw = painter_.measure(c.value, kValueSize, true);
            painter_.text(w - kPad - vw, y + baseline, c.value, kValueSize, value_color(c), 1.0f, true);
        }
        y += kRow;
    }
    if (graphs) {
        for (const bool display : {false, true}) {
            painter_.text(kPad, y + baseline, display ? "DISPLAY FRAME TIME" : "REAL FRAME TIME", kLabelSize, kDim);
            graph(painter_, kPad, y + kRow, w - kPad * 2.0f, kGraphH, display ? s.display_graph : s.real_graph,
                  s.refresh_ms, display ? kText : kGreen);
            y += kRow + kGraphH;
        }
    }
    painter_.end();
    return true;
}

} // namespace mhf::overlay
