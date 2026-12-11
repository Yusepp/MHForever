// Game settings: one copy's settings in tabs. Controls are in controls.cpp.

#include "shell.hpp"

#include "base/resolution.hpp"
#include "format.hpp"
#include "rows.hpp"
#include "theme.hpp"
#include "widgets.hpp"
#include "vulkan_effects.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <regex>

namespace mhf::launcher::ui {

using namespace theme;

namespace {

constexpr int kSlotHover = 0, kSlotOn = 1;

using Choices = std::vector<std::pair<Json, std::string>>;

template <class T> Choices numbers(std::initializer_list<T> values, std::string (*label)(T)) {
    Choices out;
    for (const T v : values) out.emplace_back(Json(static_cast<double>(v)), label(v));
    return out;
}

// The settings the graphics presets set (vkPresetMasks): their order is the effects' below.
constexpr std::array<const char *, 22> kEffects{
    "vkSunShadows",    "vkRayTracing", "vkContactShadows", "vkDynamicLights", "vkAo",           "vkSsgi",
    "vkSpecular",      "vkPbrMaterials", "vkWaterReflections", "vkVolumetricFog", "vkFroxelFog", "vkWeather",
    "vkSoftParticles", "vkCombatVfx",  "vkBloom",          "vkKillcamDof",    "vkVignette",
    "vkTemporalFilter", "vkSoftShadows", "vkColorGrading", "vkRtGi", "vkRtGiContact"};
struct Preset {
    const char *name;
    bool lighting;
    int aa;
    std::array<bool, 22> effects;
};
constexpr Preset kPresets[] = {
    {"Original", false, 0, {}},
    {"Medium", true, 1, {true, false, false, true, true, false, true, false, true, false, false, true, true, true, true, false, false, false, false, true, false, false}},
    {"High", true, 1, {true, false, true, true, true, true, true, true, true, true, true, true, true, true, true, true, true, true, true, true, false, false}},
    {"Ultra", true, 2, {true, true, true, true, true, true, true, true, true, true, true, true, true, true, true, true, true, true, true, true, true, true}},
};
constexpr const char *kPresetHelp[] = {
    "Classic PSP presentation with modern resolution scaling and no post-processing.",
    "Balanced Vulkan lighting, shadows, water, weather, and combat VFX with FXAA.",
    "Full modern Vulkan renderer with SSGI, PBR, froxel volumetrics, and FXAA.",
    "Everything enabled with SMAA and VK_KHR_ray_query hardware ray-traced shadows.",
    "Custom mix of anti-aliasing and Vulkan rendering features.",
};

// 0 Off, 1 FXAA, 2 SMAA; older saved 2 (MSAA 4x) and 3 (TAA) select SMAA, as in the game.
int aa_mode(const Json &s) {
    const int aa = static_cast<int>(s["aaMode"].as_number(1));
    return aa <= 0 ? 0 : aa == 1 ? 1 : 2;
}
// An effect's default when launcher.json lacks it: its bit in kVkEffectDefault.
bool effect_default(std::string_view key) {
    const auto *e = std::ranges::find(psp::kVulkanEffectSettings, key, &psp::VulkanEffectSetting::key);
    return e == std::end(psp::kVulkanEffectSettings) || (psp::kVkEffectDefault & e->bit) != 0u;
}
bool effect_on(const Json &s, const char *key) { return s[key].as_bool(effect_default(key)); }

// The preset the settings match (0..3), or 4: custom.
int preset_of(const Json &s) {
    const int aa = aa_mode(s);
    if (!s["enhancedLighting"].as_bool()) return aa == 0 ? 0 : 4;
    for (int p = 1; p <= 3; ++p) {
        if (aa != kPresets[p].aa) continue;
        bool match = true;
        for (std::size_t i = 0; i < kEffects.size() && match; ++i) match = effect_on(s, kEffects[i]) == kPresets[p].effects[i];
        if (match) return p;
    }
    return 4;
}

struct Effect {
    const char *key, *label, *help;
};
constexpr Effect kLighting[] = {
    {"vkSunShadows", "Projected sun shadows", "2048×2048 orthographic 3D shadows cast by monsters, hunter, and terrain."},
    {"vkSoftShadows", "Soft & far sun shadows", "Sharp at contact, softer with distance (per biome); a second map reaches about 116 m."},
    {"vkRayTracing", "Hardware RT shadows (Ultra)", "VK_KHR_ray_query ray-traced sun shadows via partitioned Static+Dynamic BVH."},
    {"vkRtGi", "Ray-traced global illumination (Ultra)",
     "Light bounced off the world around you: shade under trees, roofs and in caves, colour from sunlit surfaces. "
     "Needs hardware RT shadows."},
    {"vkRtGiContact", "RT GI contact detail (Ultra)",
     "A bounce ray per pixel for the ray-traced GI: shade and colour from walls, ledges and monsters right beside a "
     "surface. Needs ray-traced GI and Temporal denoise."},
    {"vkContactShadows", "Contact shadows", "Short-range screen-space grounding under feet and props."},
    {"vkDynamicLights", "Dynamic point lights", "World-space lights for fireballs, campfires, combat hits, and boss auras."},
    {"vkAo", "Ambient occlusion", "Multi-bounce horizon shading inside crevices and corners."},
    {"vkSsgi", "Indirect bounce (SSGI)", "Subtle colored bounce light from nearby illuminated surfaces."},
    {"vkTemporalFilter", "Temporal denoise", "Reuses previous frames to steady AO, contact shadows and bounce light. Not TAA."},
    {"vkSpecular", "Hemisphere bounce", "Sky and ground ambient hemisphere tinting per biome."},
};
constexpr Effect kMaterials[] = {
    {"vkPbrMaterials", "PBR material packs", "Uses optional _n normal, _r roughness/metallic, and _e emissive pack maps."},
    {"vkWaterReflections", "Water waves & reflections",
     "Area-aware animated water ripples, Beer-Lambert depth tint, and screen-space reflections."},
};
constexpr Effect kAtmosphere[] = {
    {"vkVolumetricFog", "Volumetric fog", "Biome height fog, Swamp ground mist and distant haze."},
    {"vkFroxelFog", "High-quality fog (3D)", "3D fog volume with drifting fog banks, shadowed sun shafts and firelight glow. Off: lighter height fog."},
    {"vkWeather", "3D weather & rain ripples",
     "Toroidal 3D rain, snow, sandstorm, embers, puddle rain ripples, and wet sheen."},
    {"vkSoftParticles", "Soft 3D particles", "Depth-softened smoke, snow, fire, and monster breath."},
    {"vkCombatVfx", "3D combat hit VFX", "120 Hz blood arcs, crit slash flares, and elemental hit bursts."},
};
constexpr Effect kPost[] = {
    {"vkBloom", "Emissive bloom & shimmer", "Selective glow on fire, lava, and lightning with rising heat haze."},
    {"vkKillcamDof", "Killcam depth of field", "Peripheral bokeh blur during the monster killcam."},
    {"vkVignette", "Moody vignette", "Subtle edge framing in caves, swamps, volcanoes, and sieges."},
    {"vkColorGrading", "Biome colour grading", "A subtle colour grade for each area, blended as you move between them."},
};

constexpr Effect kCombat[] = {
    {"guildQuestScaling", "Dynamic Guild quest scaling",
     "Scales large-monster HP and part stagger in Guild quests to the active hunter count (1–4 players)."},
    {"damageNumbers", "Floating damage numbers", "Displays World/Rise/Wilds-style floating damage numbers when hitting monsters."},
    {"betterSharpness", "Better sharpness gauge", "Shows how much of each sharpness tier is left during a quest."},
    {"capturableIndicator", "Capturable monster indicator", "Turns a capturable large monster's minimap dot cyan instead of pink."},
    {"questStartTracker", "Quest-start monster tracker (60s)",
     "Reveals large monsters on the map for the first minute of each quest, then expires naturally."},
    {"infiniteWhetstone", "Infinite whetstone",
     "Sharpen without consuming Whetstones (supplies a temporary Whetstone if none carried)."},
    {"infinitePaintballs", "Infinite paintballs",
     "Throw Paintballs without consuming them (supplies a temporary Paintball if none carried)."},
    {"hornSongs", "Show hunting horn songs",
     "Displays the hunting horn's songs, the song being played and active effects during quests."},
};
constexpr Effect kGathering[] = {
    {"gatheringAssistance", "Gathering assistance",
     "Shows nearby gathering, fishing, and carving targets; Circle selects a usable pickaxe, bug net, or bait."},
    {"infiniteGatheringTools", "Infinite gathering tools",
     "Mine, catch bugs, and fish without carrying pickaxes, bug nets, or bait (uses a temporary high-tier tool and "
     "removes it afterward)."},
    {"questBoxIcons", "Quest camp box icons",
     "Shows contextual gathering-style icons near the camp Blue Supply Box and Red Delivery Box (red X when carrying "
     "nothing to deliver)."},
    {"fastSupplyBox", "Fast supply box", "Shortens the delay between items taken from the supply box."},
    {"modernCarving", "Modern carving", "Hold Circle to repeat gathering, carving, mining, and bug-catching at the same spot."},
    {"invulnerableCarveQuest", "Invulnerable post-quest carving",
     "Ignores hits, roars and wind while carving after Quest Clear; normal vulnerability resumes right away."},
    {"skipQuestClearTimer", "Skip post-quest countdown",
     "Hold Select after Quest Clear to fast-forward the 60-second return countdown."},
    {"questAutoclear", "Quest auto-clear", "Hold L + R + Select for 2 seconds during a quest to complete it."},
    {"keyQuestMarkers", "Show key quest markers",
     "Marks Village and Guild Hall key quests with a gold key, including completed quests."},
    {"comboBooksFromBox", "Combo books from item box",
     "Guarantees 100% combine rate once you own all 5 Books of Combos (in Item Box or Pouch)."},
    {"itemPouchLoadouts", "Hunter loadouts (Item & Armor sets)",
     "Press Select in your House or Guild Hall Item Box to save and load up to 5 Item & Armor Sets."},
    {"smithyTrees", "Smithy trees (weapons & armor sets)",
     "Hold Select on the smithy menus for weapon upgrade trees, armor sets with skills, and a wishlist; forge straight "
     "from the tree."},
    {"smithyBrowse", "Smithy: browse with panels open",
     "Keeps the smithy list scrollable while the materials or Info panel is open."},
};
constexpr Effect kFdx[] = {
    {"fdxHoldToGather", "Hold to gather", "Hold the gather button while crouched to keep gathering."},
    {"fdxTrueRaw", "True raw", "Weapons show their true raw attack."},
    {"fdxInstantSupply", "Instant supply box", "Removes the delay when taking items from the supply box."},
    {"fdxFelyneSkills", "Visible Felyne skills", "Shows each Felyne's skill set."},
    {"fdxDrinkBuff", "Gathering Hall drink buff",
     "Press Circle at the Gathering Hall table for a health and stamina bonus based on your Felyne chefs."},
    {"fdxLaoEarlyKill", "Early Lao-Shan Lung kill", "Lao-Shan Lung can be killed before the last area."},
    {"fdxSnsDebuff", "Sword & Shield as in Dos", "Sword & Shield sharpness and damage multiplier of 1.2 instead of 1.5."},
    {"fdxOfflineTreasure", "Offline treasure quests", "Treasure quests can be taken alone in the offline Gathering Hall."},
    {"fdxFileReplacer", "File replacer", "Loads replacement files from FDXDAT/NATIVEPSP on the memory stick."},
};
constexpr Effect kFuc[] = {
    {"fucDosAudio", "Dos battle themes",
     "Replaces the Jungle, Desert, Swamp, Snowy Mountain, Volcano and Tower battle themes with those from Monster Hunter "
     "Dos."},
    {"fucHornTweak", "Hunting horn tweak",
     "Notes clear only when the weapon is sheathed; side swings deal more damage and the hilt jab cuts."},
    {"fucLaoEarlyKill", "Early Lao-Shan Lung kill",
     "Lao-Shan Lung, Ash Lao-Shan Lung and Shen Gaoren can be killed before area 5. Online, a player with the patch must "
     "enter the area first."},
    {"fucFullChest", "Guildhall full chest", "Equipment can be changed at the Guildhall item chest. Offline only."},
    {"fucDrinkBuff", "Guildhall drink buff",
     "Press Circle at the Guildhall table for a health and stamina bonus based on your Felyne chefs."},
};

Choices pairs(std::initializer_list<std::pair<const char *, const char *>> list) {
    Choices out;
    for (const auto &[v, label] : list) out.emplace_back(Json(std::string(v)), label);
    return out;
}
Choices camera_positions() {
    return numbers<int>({1, 2, 3, 4, 5}, [](int n) { return std::to_string(n); });
}

std::string region_tag(const Json &game) {
    const std::string r = game["region"].as_string();
    return r == "Europe" ? "EU" : r == "North America" ? "NA" : r == "Japan" ? "JP" : r;
}

// Where a copy keeps its saves (launcher install::game_saves_dir).
std::string copy_saves_path(std::string folder, const std::string &disc) {
    const char sep = folder.find('\\') != std::string::npos ? '\\' : '/';
    while (!folder.empty() && (folder.back() == '/' || folder.back() == '\\')) folder.pop_back();
    return folder + sep + disc + sep + "PSP" + sep + "SAVEDATA";
}

std::string bytes_label(double n) {
    char text[32];
    if (n >= 1024.0 * 1024 * 1024) std::snprintf(text, sizeof text, "%.1f GB", n / (1024.0 * 1024 * 1024));
    else std::snprintf(text, sizeof text, "%d MB", std::max(1, static_cast<int>(std::lround(n / (1024.0 * 1024)))));
    return text;
}
// 6124 -> "6,124" (toLocaleString('en')).
std::string count_label(double n) {
    std::string digits = std::to_string(static_cast<long long>(n));
    for (int i = static_cast<int>(digits.size()) - 3; i > 0; i -= 3) digits.insert(static_cast<std::size_t>(i), ",");
    return digits;
}
// The launcher's pack summary without the ini's name, which says nothing to a player.
std::string pack_summary(const std::string &summary) {
    std::string s = std::regex_replace(summary, std::regex(R"(\s*\([^)]*\.ini\))", std::regex::icase), "");
    std::smatch m;
    if (std::regex_search(s, m, std::regex(R"(\d+)"))) s = m.prefix().str() + count_label(std::stod(m.str())) + m.suffix().str();
    return s;
}

// .srow laid out as a column (the install, review and import blocks): the label over its buttons.
int block_row(Layout &l, int parent) {
    Box b;
    b.gap = 10;
    b.padding = Insets(18, 0);
    b.paint_over = [](Canvas &c, const Rect &r) { c.fill({r.x, r.bottom() - 1, r.w, 1}, 0, kLine); };
    return l.add(parent, std::move(b));
}
int label_box(Layout &l, int parent) {
    Box b;
    b.gap = 4;
    return l.add(parent, std::move(b));
}
void bold(Ui &ui, Layout &l, int parent, std::string s) { paragraph(ui, l, parent, std::move(s), body(700, 16), kInk, 1.4f); }
void help(Ui &ui, Layout &l, int parent, std::string s, Rgba color = kMute) {
    paragraph(ui, l, parent, std::move(s), body(400, 13), color, 1.36f);
}
// .slabel span.path: ponytail: a monospace face in the web launcher; Manrope until the native one ships one.
void path_line(Ui &ui, Layout &l, int parent, std::string s) { paragraph(ui, l, parent, std::move(s), body(400, 12), kInk, 1.36f); }

// .section-sub
void sub_heading(Ui &ui, Layout &l, int parent, const char *s) {
    Box b;
    b.padding = Insets(18, 0, 2, 0);
    text(ui, l, l.add(parent, std::move(b)), upper(s), body(700, 12, 0.08f), kAccent);
}

} // namespace

// ------------------------------------------------------------------ rows of one setting

void Shell::toggle_row(Ui &ui, Layout &l, int parent, const std::string &key, std::string label, std::string help,
                       bool fallback) {
    const Row r = setting_row(ui, l, parent, std::move(label), std::move(help));
    const bool on = state_["settings"][key].as_bool(fallback);
    toggle(ui, l, r.row, "gs." + key, on, [this, key, on] { set_setting(key, !on); });
}

void Shell::choice_row(Ui &ui, Layout &l, int parent, const std::string &key, std::string label, std::string help,
                       const Choices &choices, const Json &fallback, bool hide_pill, bool disabled) {
    const Row r = setting_row(ui, l, parent, std::move(label), std::move(help));
    const Json &value = state_["settings"][key].is_null() ? fallback : state_["settings"][key];
    std::vector<Option> options;
    int at = 0;
    for (std::size_t i = 0; i < choices.size(); ++i) {
        options.push_back({choices[i].second});
        const Json &v = choices[i].first;
        if (v.is_number() ? value.as_number(-1e9) == v.as_number() : value.as_string("\x01") == v.as_string()) {
            at = static_cast<int>(i);
        }
    }
    segmented(ui, l, r.row, "gs." + key, options, at,
              [this, key, choices](int i) { set_setting(key, choices[static_cast<std::size_t>(i)].first); }, true,
              hide_pill, disabled);
}

void Shell::percent_row(Ui &ui, Layout &l, int parent, const std::string &key, std::string label, std::string help,
                        float min, float max, float step, float fallback) {
    const Row r = setting_row(ui, l, parent, std::move(label), std::move(help));
    const auto value = static_cast<float>(state_["settings"][key].as_number(fallback));
    const int s = slider(ui, l, r.row, "gs." + key, value, min, max, step,
                         [](float v) { return std::to_string(static_cast<int>(std::lround(v))) + "%"; },
                         [this, key](float v) { set_setting(key, static_cast<double>(std::lround(v))); }, 52);
    l[s].grow = 0; // flex: 0 1 300px
    l[s].basis = 300;
}

// ------------------------------------------------------------------ the page

void Shell::game_settings(Ui &ui, Layout &l, int page) {
    // What the page starts from each time it opens.
    if (game_mounted_ != page_mounted_) {
        game_mounted_ = page_mounted_;
        game_tab_ = first_tab_;
        first_tab_ = GameTab::Graphics;
        helixsr_asking_ = pack_confirm_ = false;
        pack_review_ = nullptr;
        sensor_asking_.clear();
        saves_scan_ = saves_done_ = nullptr;
        controls_pad_ = false;
        recording_.clear();
        key_notice_.clear();
    }
    Box column;
    column.gap = 22;
    column.max_w = 900;
    const int parent = l.add(page, std::move(column));

    const Json *game = selected_game();
    if (game == nullptr && state_["games"].is_array() && !state_["games"].as_array().empty()) {
        game = &state_["games"].as_array().front();
    }
    // Freedom Unite's own enhancements; other games have none yet.
    const bool enhanced = game == nullptr || (*game)["id"].as_string() == "mhfu";
    rise(l,
         page_title(ui, l, parent,
                    game != nullptr ? (*game)["title"].as_string() + " (" + region_tag(*game) + ")" : "Game settings",
                    "Saved automatically for this copy of the game. Changes apply the next time the game starts."),
         0);
    game_tabs(ui, l, parent);
    switch (game_tab_) {
    case GameTab::Display: display_tab(ui, l, parent, enhanced); break;
    case GameTab::Graphics: graphics_tab(ui, l, parent); break;
    case GameTab::Perf: perf_tab(ui, l, parent); break;
    case GameTab::Gameplay: gameplay_tab(ui, l, parent, game, enhanced); break;
    case GameTab::Controls: controls_tab(ui, l, parent); break;
    case GameTab::Audio: audio_tab(ui, l, parent); break;
    case GameTab::Copy: copy_tab(ui, l, parent, game); break;
    }
}

// .settings-tabs
void Shell::game_tabs(Ui &ui, Layout &l, int parent) {
    static constexpr std::pair<GameTab, const char *> kTabs[] = {
        {GameTab::Display, "Display"},   {GameTab::Graphics, "Graphics"}, {GameTab::Perf, "Perf. Monitor"},
        {GameTab::Gameplay, "Gameplay"}, {GameTab::Controls, "Controls"}, {GameTab::Audio, "Audio"},
        {GameTab::Copy, "Saves & Copy"}};
    Box bar;
    bar.axis = Axis::Row;
    bar.wrap = true;
    bar.gap = 6;
    bar.padding = 6;
    bar.paint = [](Canvas &c, const Rect &r) {
        c.fill(r, 18, hex(0x000000, 0.35f));
        c.stroke(r, 18, 1, kLine);
    };
    const int b = l.add(parent, std::move(bar));
    for (const auto &[tab, label] : kTabs) {
        const int id = ui.target(std::string("gs.tab.") + label, [this, tab] {
            game_tab_ = tab;
            recording_.clear();
        }, {.role = Role::Tab, .name = label, .checked = static_cast<std::int8_t>(game_tab_ == tab)});
        const Ui::State s = ui.state(id);
        const bool on = game_tab_ == tab;
        const float hover = ui.tween(id, kSlotHover, s.hover && !on ? 1 : 0, 0.2, kCssEase);
        const float lit = ui.tween(id, kSlotOn, on ? 1 : 0, 0.2, kCssEase);
        Box t;
        t.axis = Axis::Row;
        t.align = Align::Center;
        t.justify = Justify::Center;
        t.grow = 1;
        t.min_w = 96;
        t.height = 40;
        t.padding = Insets(0, 16);
        t.target = id;
        t.paint = [hover, lit](Canvas &c, const Rect &r) {
            if (lit > 0) c.shadow(r, 12, {0, 8, 24, -8, kAccent}, lit);
            c.fill(r, 12, mix(mix(hex(0xffecd2, 0), warm(0.06f), hover), kAccent, lit));
        };
        focus_ring(t, s, 12);
        text(ui, l, l.add(b, std::move(t)), label, display(700, 14), mix(mix(kMute, kInk, hover), kOnAccent, lit));
    }
}

// ------------------------------------------------------------------ Display

void Shell::display_tab(Ui &ui, Layout &l, int parent, bool enhanced) {
    const Json &s = state_["settings"];
    {
        const int sec = section(ui, l, parent, "Display & Performance");
        rise(l, sec, 0.03);
        const int scale = std::clamp(static_cast<int>(s["scale"].as_number(1)), 1, 10);
        Choices scales;
        for (int i = 1; i <= 10; ++i) scales.emplace_back(Json(static_cast<double>(i)), resolution_name(i));
        choice_row(ui, l, sec, "scale", "Internal resolution", resolution(scale) + (scale == 4 ? " (recommended)" : ""),
                   scales, Json(1.0));

        const int fg = static_cast<int>(s["frameGen"].as_number(0));
        std::string fg_help;
        if (fg == 0) fg_help = "Off shows only real frames, rendered up to the frame-rate limit.";
        else if (fg == 1) fg_help = "Auto fills every screen refresh with an evenly timed frame, whatever the real frame rate. Needs the native render clock.";
        else fg_help = "×" + std::to_string(fg) + " — shows " + std::to_string(fg - 1) + " generated frame" + (fg > 2 ? "s" : "") +
                       " after each real frame, also beyond the refresh rate. Needs the native render clock.";
        choice_row(ui, l, sec, "frameGen", "Frame generation", fg_help,
                   numbers<int>({0, 1, 2, 3, 4}, [](int m) { return m == 0 ? std::string("Off") : m == 1 ? std::string("Auto") : "×" + std::to_string(m); }),
                   Json(0.0));

        const int fps = static_cast<int>(s["fps"].as_number(1));
        std::string fps_help;
        if (fps == 1) fps_help = "Lowest latency for your display: on a G-SYNC/FreeSync (VRR) screen, a cap just under its refresh "
                                 "(171 FPS at 180 Hz) keeps every frame tear-free inside its range; otherwise as fast as your GPU allows.";
        else if (fps == 0) fps_help = "No limit: renders as fast as your GPU allows, past the refresh rate; each refresh shows the newest frame.";
        else if (fg >= 2) {
            fps_help = "Shows at most " + std::to_string(fps) + " FPS: " + std::to_string(static_cast<int>(std::lround(static_cast<double>(fps) / fg))) +
                       " real frames, each followed by generated ones.";
        } else if (fg == 1) fps_help = "Auto fills every refresh; real frames are held to " + std::to_string(fps) + " FPS.";
        else fps_help = "Shows at most " + std::to_string(fps) + " FPS.";
        choice_row(ui, l, sec, "fps", "Frame rate limit", fps_help,
                   numbers<int>({0, 1, 30, 60, 90, 120, 144, 180, 200, 240, 360}, [](int n) {
                       return n == 1 ? std::string("Auto") : n == 0 ? std::string("Off") : std::to_string(n);
                   }),
                   Json(1.0));
        toggle_row(ui, l, sec, "fullscreen", "Fullscreen",
                   "Starts the game in fullscreen. Press F11 or Alt+Enter to switch while playing.");
        if (enhanced) toggle_row(ui, l, sec, "widescreen", "Widescreen", "Fills wide windows and screens with a wider view.");
        end_section(l, sec);
    }
    {
        const int sec = section(ui, l, parent, "Interface & Typography");
        rise(l, sec, 0.06);
        if (enhanced) {
            const int hud = static_cast<int>(s["hudSize"].as_number(100));
            choice_row(ui, l, sec, "hudSize", "HUD scale",
                       hud == 100 ? "Original size." : "Quest HUD at " + std::to_string(hud) + "% of its original size.",
                       numbers<int>({100, 90, 80, 70, 60, 50}, [](int n) { return std::to_string(n) + "%"; }), Json(100.0));
        }
        const std::string font = s["textFontName"].as_string();
        const Row r = setting_row(ui, l, sec, "Text font",
                                  font.empty() ? "Default font with HD text. Choose a .ttf or .otf file to use your own."
                                               : font + ". Large fonts may overlap.");
        const int actions = row_actions(l, r.row);
        l[actions].gap = 10;
        ghost_button(ui, l, actions, "gs.font", "Choose…", [this] {
            backend_.text_font(true, [this](Json res) {
                state_ = res["state"];
                if (!res["error"].as_string().empty()) say(res["error"].as_string());
                else if (res["picked"].as_bool()) say("Font set");
            });
        }, {}, GhostSize::Mid);
        if (!font.empty()) {
            ghost_button(ui, l, actions, "gs.fontDefault", "Default",
                         [this] { backend_.text_font(false, [this](Json res) { state_ = res["state"]; }); }, {}, GhostSize::Mid);
        }
        end_section(l, sec);
    }
}

// ------------------------------------------------------------------ Graphics

void Shell::graphics_tab(Ui &ui, Layout &l, int parent) {
    const Json &s = state_["settings"];
    const bool lighting = s["enhancedLighting"].as_bool();
    const int upscaler = s["upscaler"].as_number(0) == 0 ? 0 : 2; // a saved DLSS, FSR4 Full or FSR3 is FSR4 now
    {
        const int sec = section(ui, l, parent, "Quality Preset, Upscaling & Anti-Aliasing");
        rise(l, sec, 0.03);
        const int preset = preset_of(s);
        const Row pr = setting_row(ui, l, sec, "Graphics quality preset", kPresetHelp[preset]);
        std::vector<Option> names;
        for (const Preset &p : kPresets) names.push_back({p.name});
        segmented(ui, l, pr.row, "gs.preset", names, preset == 4 ? 0 : preset, [this](int i) {
            const Preset &p = kPresets[i];
            Json partial;
            partial["enhancedLighting"] = p.lighting;
            partial["aaMode"] = static_cast<double>(p.aa);
            if (i > 0) {
                for (std::size_t e = 0; e < kEffects.size(); ++e) partial[kEffects[e]] = p.effects[e];
            }
            set_settings(partial);
        }, true, preset == 4);

        choice_row(ui, l, sec, "upscaler", "Upscaling",
                   upscaler == 0 ? "Off — the 3D renders at the display resolution."
                                 : "FSR4 — HelixSR's FSR 4.1.2 Lite network, for any Vulkan GPU.",
                   {{Json(0.0), "Off"}, {Json(2.0), "FSR4"}}, Json(0.0));
        helixsr_rows(ui, l, sec, upscaler);
        if (upscaler != 0) {
            choice_row(ui, l, sec, "fsrQuality", "Upscaling quality",
                       "Controls internal 3D render scale before upscaling to display resolution (2D HUD always renders at "
                       "native resolution).",
                       {{Json(0.0), "Native AA"}, {Json(1.0), "Ultra Q"}, {Json(2.0), "Quality"}, {Json(3.0), "Balanced"},
                        {Json(4.0), "Perf"}, {Json(5.0), "Ultra P"}},
                       Json(2.0));
        }
        const int aa = aa_mode(s);
        const char *aa_help = upscaler != 0 ? "The upscaler anti-aliases while it upscales — turn Upscaling off to choose a method."
                              : aa == 0     ? "Off — sharpest native pixels with zero smoothing."
                              : aa == 1     ? "FXAA — fast edge smoothing before the 2D HUD; slightly softens textures."
                                            : "SMAA — reconstructs edge shapes before the 2D HUD; keeps textures sharp.";
        const Row ar = setting_row(ui, l, sec, "Anti-aliasing", aa_help);
        segmented(ui, l, ar.row, "gs.aaMode", {{"Off"}, {"FXAA"}, {"SMAA"}}, aa,
                  [this, upscaler](int i) {
                      if (upscaler == 0) set_setting("aaMode", static_cast<double>(i));
                  },
                  true, upscaler != 0, upscaler != 0);
        toggle_row(ui, l, sec, "enhancedLighting", "Enhanced Vulkan lighting",
                   "Master switch for modern lighting, shadows, PBR, water, weather, and post-processing. Also adjustable "
                   "live in-game from Esc → Graphics.");
        end_section(l, sec);
    }
    const auto effects = [&](int sec, const auto &list) {
        for (const Effect &e : list) toggle_row(ui, l, sec, e.key, e.label, e.help, effect_default(e.key));
    };
    if (lighting) {
        const auto group = [&](const char *title, double delay, const auto &list) {
            const int sec = section(ui, l, parent, title);
            rise(l, sec, delay);
            effects(sec, list);
            end_section(l, sec);
        };
        group("Lighting & Shadows", 0.05, kLighting);
        group("Atmosphere & World VFX", 0.07, kAtmosphere);
        group("Post-Processing", 0.09, kPost);
    }
    const int sec = section(ui, l, parent, "Materials, Water & Textures");
    rise(l, sec, 0.11);
    if (lighting) effects(sec, kMaterials);
    toggle_row(ui, l, sec, "smoothTextures", "Smooth texture filtering", "Applies bilinear filtering to the game's textures.");
    sub_heading(ui, l, sec, "HD Texture Pack");
    texture_pack_rows(ui, l, sec);
    if (!s["texturePack"].as_string().empty() && s["texturePackEnabled"].as_bool()) {
        toggle_row(ui, l, sec, "packMipmaps", "Mipmaps", "Smooths distant textures and reduces shimmering.");
        choice_row(ui, l, sec, "anisotropy", "Anisotropic filtering", "Sharpens textures viewed at an angle.",
                   numbers<int>({1, 2, 4, 8, 16}, [](int n) { return n == 1 ? std::string("Off") : std::to_string(n) + "×"; }),
                   Json(16.0));
    }
    end_section(l, sec);
}

// FSR4's install (HelixSR's license accepted first), shown while FSR4 is chosen and missing, or being installed.
void Shell::helixsr_rows(Ui &ui, Layout &l, int parent, int upscaler) {
    const Json &h = state_["helixsr"];
    const bool missing = upscaler != 0 && !h["fsr4"].as_bool();
    if (!helixsr_ && !missing) return;
    const auto run = [this](const char *what) {
        const Json r = backend_.helixsr(what);
        state_ = r["state"];
        if (!r["error"].as_string().empty()) say(r["error"].as_string());
        else if (std::string_view(what) != "cancel" && !helixsr_) helixsr_ = Progress{0, "starting"};
    };
    if (helixsr_) {
        const int row = block_row(l, parent);
        const int lab = label_box(l, row);
        bold(ui, l, lab, "Installing HelixSR… " + std::to_string(static_cast<int>(std::lround(helixsr_->fraction * 100))) + "%");
        path_line(ui, l, lab, helixsr_->text);
        progress(ui, l, row, "gs.helixsr.bar", helixsr_->fraction, 420);
        ghost_button(ui, l, row_actions(l, row), "gs.helixsr.cancel", "Cancel", [run] { run("cancel"); }, {}, GhostSize::Mid);
        return;
    }
    if (!h["installable"].as_bool()) {
        setting_row(ui, l, parent, "FSR4 is not installed",
                    "This copy of MHForever has no HelixSR installer (tools/install-helixsr).");
        return;
    }
    const int row = block_row(l, parent);
    const int lab = label_box(l, row);
    bold(ui, l, lab, "FSR4 is not installed");
    help(ui, l, lab, "MHForever downloads HelixSR (about 280 MB) and keeps its FSR4 (40 MB). A minute or two.");
    if (helixsr_asking_) {
        help(ui, l, lab, "Installing means you accept HelixSR's Freeware License:");
        path_line(ui, l, lab, "https://github.com/lonewolf0622/HelixSR");
    }
    const int actions = row_actions(l, row);
    if (!helixsr_asking_) {
        ghost_button(ui, l, actions, "gs.helixsr.ask", "Install…", [this] { helixsr_asking_ = true; }, {}, GhostSize::Mid);
    } else {
        ghost_button(ui, l, actions, "gs.helixsr.install", "Accept and install", [this, run] {
            helixsr_asking_ = false;
            run("install");
        }, {}, GhostSize::Mid);
        ghost_button(ui, l, actions, "gs.helixsr.no", "Not now", [this] { helixsr_asking_ = false; }, {}, GhostSize::Mid);
    }
}

// An HD texture pack in PPSSPP's format: choosing a folder reviews it first; nothing is used or copied until the player
// says how (copied into MHForever's folder, or loaded from where it is).
void Shell::texture_pack_rows(Ui &ui, Layout &l, int parent) {
    const Json &s = state_["settings"];
    const std::string pack = s["texturePack"].as_string();
    const auto run = [this](const std::string &mode, std::function<void(const Json &)> then = {}) {
        backend_.texture_pack(mode, [this, then = std::move(then)](Json r) {
            state_ = r["state"];
            if (!r["error"].as_string().empty()) say(r["error"].as_string());
            if (then) then(r);
        });
    };
    {
        const Row r = setting_row(ui, l, parent, "HD textures",
                                  "Replaces the game's textures with a PPSSPP-format pack. Select the folder that contains "
                                  "textures.ini.");
        if (!pack.empty()) {
            path_line(ui, l, r.label, pack);
            help(ui, l, r.label,
                 pack_summary(s["texturePackSummary"].as_string()) +
                     (state_["texturePackInstalled"].as_bool() ? " · Stored in MHForever" : " · Loaded from its folder"));
        } else {
            path_line(ui, l, r.label, "No pack selected");
        }
        const int actions = row_actions(l, r.row);
        if (!pack_copy_) {
            ghost_button(ui, l, actions, "gs.pack.choose", pack.empty() ? "Choose a pack…" : "Change…", [this, run] {
                run("review", [this](const Json &res) {
                    if (res["picked"].as_bool() && res["review"].is_object()) {
                        pack_review_ = res["review"];
                        if (!pack_review_["ok"].as_bool()) say(pack_review_["error"].as_string());
                    }
                });
            }, {}, GhostSize::Mid);
        }
        if (!pack.empty() && !pack_copy_ && !pack_confirm_) {
            ghost_button(ui, l, actions, "gs.pack.remove", "Remove", [this, run] {
                if (state_["texturePackInstalled"].as_bool()) pack_confirm_ = true;
                else run("none");
            }, {}, GhostSize::Mid);
        }
        if (pack_confirm_) {
            ghost_button(ui, l, actions, "gs.pack.delete", "Delete the copy", [this, run] {
                run("none", [this](const Json &) {
                    pack_confirm_ = false;
                    say("Texture pack deleted");
                });
            }, {}, GhostSize::Mid, true);
            ghost_button(ui, l, actions, "gs.pack.keep", "Keep it", [this] { pack_confirm_ = false; }, {}, GhostSize::Mid);
        }
        if (!pack.empty()) {
            const bool on = s["texturePackEnabled"].as_bool();
            toggle(ui, l, actions, "gs.pack.on", on, [run, on] { run(on ? "off" : "on"); });
        }
    }
    if (pack_review_.is_object() && pack_review_["ok"].as_bool() && !pack_copy_) {
        const Json &rv = pack_review_;
        const int row = block_row(l, parent);
        const int lab = label_box(l, row);
        bold(ui, l, lab, "Pack ready");
        path_line(ui, l, lab, rv["folder"].as_string());
        std::string line = rv["label"].as_string() + " · " + count_label(rv["keys"].as_number()) + " textures · " +
                           bytes_label(rv["bytes"].as_number());
        if (rv["missing"].as_number() > 0) line += " · " + count_label(rv["missing"].as_number()) + " missing (original textures used instead)";
        help(ui, l, lab, line);
        if (rv["installed"].as_bool()) help(ui, l, lab, "Already stored in MHForever.");
        if (rv["warnings"].is_array()) {
            for (const Json &w : rv["warnings"].as_array()) help(ui, l, lab, w.as_string());
        }
        const int actions = row_actions(l, row);
        if (!rv["installed"].as_bool()) {
            ghost_button(ui, l, actions, "gs.pack.copy", "Copy to MHForever", [this, run] {
                run("copy", [this](const Json &r) {
                    if (r["error"].as_string().empty()) pack_copy_ = Progress{0, ""};
                });
            }, {}, GhostSize::Mid);
        }
        ghost_button(ui, l, actions, "gs.pack.use", "Load from folder", [this, run] {
            run("use", [this](const Json &r) {
                if (!r["error"].as_string().empty()) return;
                pack_review_ = nullptr;
                say("Texture pack enabled");
            });
        }, {}, GhostSize::Mid);
        ghost_button(ui, l, actions, "gs.pack.cancelReview", "Cancel", [this] { pack_review_ = nullptr; }, {}, GhostSize::Mid);
    }
    if (pack_copy_) {
        const int row = block_row(l, parent);
        const int lab = label_box(l, row);
        bold(ui, l, lab, "Copying the texture pack… " + std::to_string(static_cast<int>(std::lround(pack_copy_->fraction * 100))) + "%");
        path_line(ui, l, lab, pack_copy_->text);
        progress(ui, l, row, "gs.pack.bar", pack_copy_->fraction, 420);
        ghost_button(ui, l, row_actions(l, row), "gs.pack.cancel", "Cancel", [run] { run("cancel"); }, {}, GhostSize::Mid);
    }
}

// ------------------------------------------------------------------ Perf. Monitor

void Shell::perf_tab(Ui &ui, Layout &l, int parent) {
    const Json &s = state_["settings"];
    const bool shown = s["perfOverlay"].as_number(0) > 0;
    {
        const int sec = section(ui, l, parent, "Performance Monitor");
        rise(l, sec, 0.03);
        Choices corners;
        const char *names[] = {"Off", "Top-left", "Top-center", "Top-right", "Bottom-right", "Bottom-center", "Bottom-left"};
        for (int i = 0; i < 7; ++i) corners.emplace_back(Json(static_cast<double>(i)), names[i]);
        choice_row(ui, l, sec, "perfOverlay", "Show performance monitor",
                   "Frame rates and hardware use, shown while playing (not over the in-game menu). Also in game from Esc > "
                   "Perf. Monitor.",
                   corners, Json(0.0));
        if (shown) {
            static constexpr const char *kLevelHelp[] = {
                "The frame rate alone.",
                "FSR4 and FG when at work, then FPS with AVG, MAX, 1% low and the frame time.",
                "Adds CPU and GPU use.",
                "Adds clocks, temperatures, VRAM and RAM.",
            };
            const int level = std::clamp(static_cast<int>(s["perfOverlayLevel"].as_number(0)), 0, 3);
            choice_row(ui, l, sec, "perfOverlayLevel", "Performance detail level", kLevelHelp[level],
                       {{Json(0.0), "FPS"}, {Json(1.0), "FPS details"}, {Json(2.0), "CPU & GPU"}, {Json(3.0), "Full details"}},
                       Json(0.0));
            if (level >= 3) kernel_metrics(ui, l, sec);
        }
        end_section(l, sec);
    }
    if (!shown) return;
    const int sec = section(ui, l, parent, "Appearance");
    rise(l, sec, 0.06);
    percent_row(ui, l, sec, "perfOverlaySize", "Text size scaling", "At 100%, its size on a 1080p screen.", 20, 140, 10, 100);
    percent_row(ui, l, sec, "perfOverlaySaturation", "Text contrast/saturation", "Lower is greyer and dimmer.", 0, 100, 10, 100);
    percent_row(ui, l, sec, "perfOverlayOpacity", "Background opacity", "The bar behind the text.", 0, 100, 10, 100);
    end_section(l, sec);
}

// Windows reads the CPU temperature only through a kernel driver: turning it on asks first, then installs PawnIO and
// MHForever's sensor service; turning it off offers to remove them.
void Shell::kernel_metrics(Ui &ui, Layout &l, int parent) {
    if (!state_["cpuSensor"]["needed"].as_bool()) return;
    const bool on = state_["settings"]["perfOverlayKernelMetrics"].as_bool();
    const bool installed = state_["cpuSensor"]["installed"].as_bool();
    const Row r = setting_row(ui, l, parent, "Enable kernel driver based metrics (CPU Temperature)",
                              installed ? "Through the PawnIO driver and MHForever's sensor service."
                                        : "Windows shows the CPU temperature only through a kernel driver.");
    toggle(ui, l, r.row, "gs.kernel", on, [this, on, installed] {
        if (sensor_busy_) return;
        if (on) {
            set_setting("perfOverlayKernelMetrics", false);
            if (installed) sensor_asking_ = "uninstall";
        } else if (installed) {
            set_setting("perfOverlayKernelMetrics", true);
        } else {
            sensor_asking_ = "install";
        }
    });
    if (sensor_asking_.empty() && !sensor_busy_) return;
    const int row = block_row(l, parent);
    const int lab = label_box(l, row);
    if (sensor_busy_) {
        bold(ui, l, lab, *sensor_busy_ + "…");
        help(ui, l, lab, "Windows may ask for administrator rights.");
    }
    if (sensor_asking_ == "install") {
        bold(ui, l, lab, "Install the PawnIO driver?");
        help(ui, l, lab,
             "MHForever downloads PawnIO (open-source and signed, also used by LibreHardwareMonitor) and installs it with "
             "a small service that shares only the CPU temperature. Windows asks for administrator rights once.");
        path_line(ui, l, lab, "https://pawnio.eu");
    } else if (sensor_asking_ == "uninstall") {
        bold(ui, l, lab, "Remove the sensor service too?");
        help(ui, l, lab,
             "Removes MHForever's sensor service, and PawnIO if MHForever installed it. Keep them to turn this back on "
             "without asking.");
    }
    if (sensor_asking_.empty()) return;
    const int actions = row_actions(l, row);
    const bool install = sensor_asking_ == "install";
    ghost_button(ui, l, actions, "gs.kernel.yes", install ? "Yes, install" : "Remove", [this] {
        const std::string mode = sensor_asking_;
        sensor_asking_.clear();
        const Json res = backend_.cpu_sensor(mode);
        state_ = res["state"];
        if (!res["error"].as_string().empty()) say(res["error"].as_string());
        else sensor_busy_ = "Starting";
    }, {}, GhostSize::Mid);
    ghost_button(ui, l, actions, "gs.kernel.no", install ? "No" : "Keep them", [this] { sensor_asking_.clear(); }, {},
                 GhostSize::Mid);
}

// ------------------------------------------------------------------ Gameplay

void Shell::gameplay_tab(Ui &ui, Layout &l, int parent, const Json *game, bool enhanced) {
    const Json &s = state_["settings"];
    const std::string disc = game != nullptr ? (*game)["discId"].as_string() : "";
    const bool fucomplete = disc == "ULJM05500-FUC";
    if (enhanced) {
        {
            const int sec = section(ui, l, parent, "Camera & Aiming");
            rise(l, sec, 0.03);
            toggle_row(ui, l, sec, "analogCamera", "Analog camera",
                       "The right stick turns and tilts the camera in proportion to how far it is pushed.");
            if (s["analogCamera"].as_bool()) {
                percent_row(ui, l, sec, "analogCameraTurnSpeed", "Analog camera turn speed",
                            "Turn speed at full stick deflection. 100% matches the D-pad.", 50, 200, 10, 100);
                percent_row(ui, l, sec, "analogCameraTiltSpeed", "Analog camera tilt speed",
                            "Tilt speed at full stick deflection.", 50, 200, 10, 100);
                toggle_row(ui, l, sec, "mouseCamera", "Mouse camera",
                           "The mouse controls the camera and bow and bowgun aiming. Press Esc to release the mouse.");
                if (s["mouseCamera"].as_bool()) {
                    percent_row(ui, l, sec, "mouseCameraSpeed", "Mouse sensitivity", "Camera sensitivity to mouse movement.",
                                25, 300, 25, 100);
                }
            }
            end_section(l, sec);
        }
        {
            const int sec = section(ui, l, parent, "Hunting & Combat QoL");
            rise(l, sec, 0.05);
            toggle_row(ui, l, sec, "trueWeaponValues", "Show true weapon values",
                       fucomplete ? "Uses FUComplete's true raw display for attack, element and status."
                                  : "Displays attack and element without the game's display multipliers.");
            for (const Effect &e : kCombat) toggle_row(ui, l, sec, e.key, e.label, e.help);
            if (s["hornSongs"].as_bool()) {
                const std::string place = s["hornSongsPlace"].as_string();
                const bool custom = place.starts_with("custom:");
                choice_row(ui, l, sec, "hornSongsPlace", "Hunting horn songs position",
                           custom ? "Custom position set in game."
                                  : "Position of the song list. It can also be moved in game from Esc > QoL.",
                           pairs({{"next-to-sheet", "Next to the sheet"},
                                  {"top-middle", "Top middle"},
                                  {"under-names", "Under the names"},
                                  {"bottom-left", "Bottom left"}}),
                           Json(std::string("next-to-sheet")), custom);
            }
            end_section(l, sec);
        }
        {
            const int sec = section(ui, l, parent, "Gathering, Camp & Menus");
            rise(l, sec, 0.07);
            for (const Effect &e : kGathering) toggle_row(ui, l, sec, e.key, e.label, e.help);
            if (s["smithyBrowse"].as_bool()) {
                toggle_row(ui, l, sec, "smithyLayout", "Smithy: improved layout",
                           "Shows the Info panel beside the item list and its materials.");
            }
            end_section(l, sec);
        }
    }
    if (disc.find("-FDX") != std::string::npos) {
        const int sec = section(ui, l, parent, "Freedom DX");
        rise(l, sec, 0.08);
        const bool have = state_["fdxData"].as_bool();
        const Row r = setting_row(ui, l, sec, "FDXDAT folder",
                                  have ? "In place: its event quests are available."
                                       : "Needed for the event quests. Choose the FDXDAT folder from your Freedom DX download.");
        ghost_button(ui, l, r.row, "gs.fdxData", have ? "Replace…" : "Choose…", [this] {
            backend_.fdx_data([this](Json res) {
                state_ = res["state"];
                if (!res["error"].as_string().empty()) say(res["error"].as_string());
                else if (res["picked"].as_bool()) say("FDXDAT folder copied");
            });
        }, {}, GhostSize::Mid);
        // Field of view as Freedom DX's byte holds it (95 is the game's own); another value shows as Default.
        choice_row(ui, l, sec, "fdxFov", "Field of view", "Camera field of view in quests.",
                   {{Json(95.0), "Default"}, {Json(111.0), "Minor"}, {Json(127.0), "Moderate"}, {Json(143.0), "Extreme"}},
                   Json(95.0));
        choice_row(ui, l, sec, "fdxCamera", "Starting camera height",
                   "Initial camera height in quests, from 1 (lowest) to 5 (highest). Default: 4.", camera_positions(), Json(4.0));
        choice_row(ui, l, sec, "fdxDosBonus", "Dos connection bonuses",
                   "The rewards of connecting to Monster Hunter Dos, with the Poogie outfit chosen.",
                   {{Json(0.0), "Off"}, {Json(1.0), "Blue Poogie"}, {Json(2.0), "Pink Poogie"}}, Json(0.0));
        for (const Effect &e : kFdx) toggle_row(ui, l, sec, e.key, e.label, e.help);
        end_section(l, sec);
    }
    if (fucomplete) {
        const int sec = section(ui, l, parent, "FUComplete");
        rise(l, sec, 0.08);
        const std::string region = s["fucSaveRegion"].as_string("ULUS10391");
        const char *name = region == "ULJM05500" ? "Japanese (Portable 2nd G)" : region == "ULUS10391" ? "North American"
                           : region == "ULES01213"                                                      ? "European"
                                                                                                        : nullptr;
        choice_row(ui, l, sec, "fucSaveRegion", "Saves", "FUComplete uses " + (name ? std::string(name) : region) + " saves.",
                   pairs({{"ULJM05500", "JP"}, {"ULUS10391", "NA"}, {"ULES01213", "EU"}}), Json(std::string("ULUS10391")));
        choice_row(ui, l, sec, "fucFov", "Field of view", "Camera field of view in quests.",
                   pairs({{"default", "Default"}, {"minor", "Minor"}, {"moderate", "Moderate"}, {"extreme", "Extreme"}}),
                   Json(std::string("default")));
        choice_row(ui, l, sec, "fucCamera", "Starting camera height",
                   "Initial camera height in quests, from 1 (lowest) to 5 (highest). Default: 4.", camera_positions(), Json(4.0));
        for (const Effect &e : kFuc) toggle_row(ui, l, sec, e.key, e.label, e.help);
        end_section(l, sec);
    }
    if (game == nullptr || (*game)["market"].as_string() != "JP") {
        const int sec = section(ui, l, parent, "Language");
        rise(l, sec, 0.09);
        const std::string lang = s["language"].as_string();
        static constexpr std::pair<const char *, const char *> kNames[] = {
            {"en", "English"}, {"fr", "Français"}, {"de", "Deutsch"}, {"es", "Español"}, {"it", "Italiano"}};
        std::string named = lang;
        for (const auto &[id, n] : kNames) {
            if (lang == id) named = n;
        }
        choice_row(ui, l, sec, "language", "Language",
                   lang.empty() ? "The game asks for a language at every start." : "The game starts in " + named + ".",
                   pairs({{"", "Ask"}, {"en", "EN"}, {"fr", "FR"}, {"de", "DE"}, {"es", "ES"}, {"it", "IT"}}),
                   Json(std::string()));
        end_section(l, sec);
    }
}

// ------------------------------------------------------------------ Audio

void Shell::audio_tab(Ui &ui, Layout &l, int parent) {
    const int sec = section(ui, l, parent, "Audio");
    rise(l, sec, 0.03);
    for (const auto &[key, label] : {std::pair{"musicVolume", "Music"}, std::pair{"sfxVolume", "Sound effects"}}) {
        const Row r = setting_row(ui, l, sec, label, "", 160);
        const auto value = static_cast<float>(state_["settings"][key].as_number(100));
        slider(ui, l, r.row, std::string("gs.") + key, value, 0, 100, 1,
               [](float v) { return std::to_string(static_cast<int>(std::lround(v))); },
               [this, k = std::string(key)](float v) { set_setting(k, static_cast<double>(std::lround(v))); });
    }
    end_section(l, sec);
}

// ------------------------------------------------------------------ Saves & Copy

void Shell::copy_tab(Ui &ui, Layout &l, int parent, const Json *game) {
    {
        const int sec = section(ui, l, parent, "Saves");
        rise(l, sec, 0.03);
        if (game != nullptr) {
            const Row r = setting_row(ui, l, sec, "Saved in", "");
            path_line(ui, l, r.label, copy_saves_path(state_["savesFolder"].as_string(), (*game)["discId"].as_string()));
        }
        import_saves(ui, l, sec, game);
        end_section(l, sec);
    }
    const int sec = section(ui, l, parent, "Your copy");
    rise(l, sec, 0.06);
    {
        const Row r = setting_row(ui, l, sec, "Your copy", game != nullptr ? (*game)["isoPath"].as_string() : "No copy added yet");
        const int actions = row_actions(l, r.row);
        l[actions].gap = 10;
        ghost_button(ui, l, actions, "gs.copy.change", game != nullptr ? "Change" : "Add my copy", [this] { add_copy(); }, {},
                     GhostSize::Mid);
        if (game != nullptr) {
            ghost_button(ui, l, actions, "gs.copy.remove", "Remove", [this, disc = (*game)["discId"].as_string()] {
                state_ = backend_.remove_game(disc);
                say("Copy removed from the library");
            }, {}, GhostSize::Mid, true);
        }
    }
    {
        const Json &exe = state_["executable"];
        const Row r = setting_row(ui, l, sec, "Decrypted executable (developer build)",
                                  exe["found"].as_bool() ? exe["path"].as_string() : "Not found");
        ghost_button(ui, l, r.row, "gs.copy.locate", "Locate", [this] { locate_executable(); }, {}, GhostSize::Mid);
    }
    end_section(l, sec);
}

// Saves made by a PSP or PPSSPP: choose the folder, see what was found, confirm.
void Shell::import_saves(Ui &ui, Layout &l, int parent, const Json *game) {
    const std::string game_id = game != nullptr && (*game)["supported"].as_bool() ? (*game)["id"].as_string() : "";
    {
        const Row r = setting_row(ui, l, parent, "Import saves",
                                  "Imports saves from a PSP memory stick or from PPSSPP. Select the SAVEDATA folder or the "
                                  "memory stick folder. Only saves from the same version of the game are supported.");
        ghost_button(ui, l, r.row, "gs.saves.choose", "Choose folder…", [this, game_id] {
            if (game_id.empty() || saves_busy_) return;
            saves_busy_ = true;
            saves_done_ = nullptr;
            backend_.scan_saves(game_id, [this](Json res) {
                saves_busy_ = false;
                if (res["picked"].as_bool() || !res["error"].as_string().empty()) saves_scan_ = std::move(res);
            });
        }, {.disabled = game_id.empty() || saves_busy_}, GhostSize::Mid);
    }
    if (saves_scan_.is_object()) {
        const Json &scan = saves_scan_;
        const int row = block_row(l, parent);
        static const Json::Array kNothing;
        const Json::Array &found = scan["found"].is_array() ? scan["found"].as_array() : kNothing;
        if (!scan["error"].as_string().empty()) help(ui, l, row, scan["error"].as_string(), kMute);
        if (found.empty() && scan["error"].as_string().empty()) help(ui, l, row, scan["note"].as_string(), kMute);
        bool replaces = false;
        for (const Json &f : found) {
            replaces = replaces || f["exists"].as_bool();
            const int lab = label_box(l, row);
            const std::string title = f["title"].as_string();
            bold(ui, l, lab, (title.empty() ? "Game data" : title) + " (" + f["folder"].as_string() + ")");
            help(ui, l, lab, f["exists"].as_bool() ? "Replaces your current save. A backup is kept." : "New save.");
        }
        if (!found.empty()) {
            const int actions = row_actions(l, row);
            l[actions].gap = 10;
            ghost_button(ui, l, actions, "gs.saves.import",
                         found.size() == 1 ? "Import this save" : "Import " + std::to_string(found.size()) + " saves",
                         [this] {
                             saves_busy_ = true;
                             saves_done_ = backend_.import_saves();
                             saves_scan_ = nullptr;
                             saves_busy_ = false;
                         },
                         {.disabled = saves_busy_}, GhostSize::Mid, replaces);
            ghost_button(ui, l, actions, "gs.saves.cancel", "Cancel", [this] { saves_scan_ = nullptr; },
                         {.disabled = saves_busy_}, GhostSize::Mid);
        }
    }
    if (saves_done_.is_object()) {
        const Json &d = saves_done_;
        const std::string error = d["error"].as_string();
        const int imported = static_cast<int>(d["imported"].as_number(0));
        std::string line = error.empty() ? "Load it from the game after pressing Play." : error;
        if (!d["backup"].as_string().empty()) line += " Previous save backed up to " + d["backup"].as_string() + ".";
        setting_row(ui, l, parent,
                    !error.empty() ? "The import did not finish" : imported == 1 ? "Save imported" : std::to_string(imported) + " saves imported",
                    line);
    }
}

} // namespace mhf::launcher::ui
