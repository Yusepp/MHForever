#pragma once

#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <istream>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>

namespace mhf::psp::vkimpl {

// Diagnostics only. A proposal can tint a draw but never participates in material resolution.
class MaterialAudit {
    // RGB444, ordered by MaterialClass. Zero means no tint.
    static constexpr std::array<unsigned, 16> colors{
        0x555, 0x17f, 0x1ef, 0xeff, 0x8df, 0xdc5, 0xa63, 0x3d4,
        0xf71, 0xf21, 0xd3e, 0x99c, 0xaff, 0x4af, 0x899, 0x718,
    };

    struct Candidate {
        unsigned material;
        char grade;
    };
    struct Counts {
        std::uint64_t last = 0, frames = 0, draws = 0;
    };
    enum class View { None, Proposed, Difference, Confidence, Unknown };
    View view_ = View::None;
    bool dump_ = false;
    std::unordered_map<unsigned, Candidate> candidates_;
    std::map<std::array<unsigned, 10>, Counts> counts_;

public:
    void init(bool dump, std::string_view mode) {
        dump_ = dump;
        if (mode == "proposed") view_ = View::Proposed;
        else if (mode == "difference") view_ = View::Difference;
        else if (mode == "confidence") view_ = View::Confidence;
        else if (mode == "unknown") view_ = View::Unknown;
        else view_ = View::None;
    }

    bool needs_candidates() const {
        return view_ != View::None && view_ != View::Unknown;
    }

    bool load(std::istream &input) {
        candidates_.clear();
        const auto parse = [](std::string_view token, int base, unsigned &value) {
            const auto *end = token.data() + token.size();
            const auto result = std::from_chars(token.data(), end, value, base);
            return result.ec == std::errc{} && result.ptr == end;
        };
        std::string hash_text, class_text, grade;
        while (input >> hash_text) {
            unsigned hash = 0, material = 0;
            if (!(input >> class_text >> grade) || !parse(hash_text, 16, hash) || !hash ||
                !parse(class_text, 10, material) || !material || material >= colors.size() ||
                grade.size() != 1 || grade[0] < 'B' || grade[0] > 'D' ||
                !candidates_.emplace(hash, Candidate{material, grade[0]}).second) {
                candidates_.clear();
                break;
            }
        }
        if (input.bad()) candidates_.clear();
        return !candidates_.empty();
    }

    bool enabled() const { return dump_ || view_ != View::None; }

    // One observation per guest batch, including frame texture cache hits.
    unsigned observe(std::uint64_t frame, unsigned stage, int zone, const char *name, unsigned data,
                     unsigned clut, unsigned width, unsigned height, unsigned format, unsigned flags,
                     unsigned current) {
        if (current >= colors.size()) return 0;
        const auto it = candidates_.find(data);
        const Candidate c = current ? Candidate{current, 'A'} :
                            it != candidates_.end() ? it->second : Candidate{0, 'E'};
        if (dump_) {
            const std::array<unsigned, 10> key{stage, static_cast<unsigned>(zone), data, clut, width,
                                               height, format, flags, current, c.material};
            auto &n = counts_[key];
            if (!n.draws || n.last != frame) ++n.frames;
            n.last = frame;
            if (++n.draws == 1) {
                std::fprintf(stderr, "[vk][mat-key] zone=%d(%s) data=0x%08x clut=0x%08x %ux%u blended=%u mat=%u "
                             "stage=%u fmt=%u alpha_test=%u depth_write=%u skinned=%u pack=%u proposed=%u grade=%c\n",
                             zone, name, data, clut, width, height, flags & 1u, current, stage, format,
                             flags >> 1 & 1u, flags >> 2 & 1u, flags >> 3 & 1u, flags >> 4 & 1u, c.material, c.grade);
            }
        }
        switch (view_) {
        case View::Proposed: return colors[c.material];
        case View::Difference: return current != c.material ? colors[c.material] : 0;
        case View::Confidence: return std::array{0x2f4u, 0x2efu, 0xfd1u, 0xf71u, 0xf24u}[c.grade - 'A'];
        case View::Unknown: return current ? 0 : 0xf1d;
        default: return 0;
        }
    }

    void finish() {
        for (const auto &[key, n] : counts_) {
            const auto &[stage, zone, data, clut, w, h, fmt, flags, mat, proposed] = key;
            std::fprintf(stderr, "[vk][mat-count] stage=%u zone=%d data=%08x clut=%08x %ux%u fmt=%u flags=%u "
                         "mat=%u proposed=%u frames=%llu draws=%llu\n", stage, static_cast<int>(zone), data, clut,
                         w, h, fmt, flags, mat, proposed, static_cast<unsigned long long>(n.frames),
                         static_cast<unsigned long long>(n.draws));
        }
        *this = MaterialAudit{};
    }
};

} // namespace mhf::psp::vkimpl
