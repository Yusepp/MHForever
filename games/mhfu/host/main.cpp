// Freedom Unite host: runs the recompiled game against the player's own ISO (docs/06-mhfu-module.md).
//
// usage: mhfu --iso <image.iso> --exe <decrypted executable> [--trace] [--memstick <dir>]
//             [--window] [--auto-dialogs] [--dump-frames <dir> [--dump-every N] [--dump-from S]] [--seconds S] [--quiet-overlays]
//             [--input "<seconds>:<button>,..."] [--name <text>] [--software] [--backend vulkan|software] [--scale N] [--fullscreen]
//             [--smooth-textures] [--texture-pack <folder> [--pack-mipmaps] [--anisotropy 1|2|4|8|16]] [--fps 30..180] [--hud-size 50-100] [--widescreen] [--true-weapon-values] [--fast-supply-box] [--quest-autoclear]
//             [--smithy-browse [--smithy-layout]]
//             [--analog-camera [--analog-camera-turn-speed 50-200] [--analog-camera-tilt-speed 50-200]]
//             [--mouse-camera [--mouse-camera-speed 25-300]]
//             [--gathering-indicators] [--auto-gathering-tools] [--modern-carving] [--invulnerable-carve-quest]
//             [--key-quest-markers] [--better-sharpness]
//             [--horn-songs [--horn-songs-place next-to-sheet|top-middle|under-names|bottom-left|custom:X,Y]]
//             [--guild-quest-scaling]
//             [--projected-shadows [--no-whole-map-shadows] [--shadow-quality 0-2] [--shadow-darkness 0-100]]
//             [--music-volume 0-100] [--sfx-volume 0-100] [--font <font file>]
//             [--language en|fr|de|es|it|jp]
//             [--keymap "south=KeyK,east=KeyL,..."] [--padmap "south=south,left_shoulder=left_shoulder+left_trigger,..."]
//             [--controls-file <path>]
//             [--adhoc-server host[:port]] [--adhoc-nick <name>] [--adhoc-mac AA:BB:CC:DD:EE:FF] [--adhoc-room CODE]
// The executable supplies the initial data sections. The launcher's installer prepares it from the player's own disc image
// (launcher/native/install/); developer builds can also point --exe at a file that matches region.toml's dev_executable.

#include "gathering.hpp"
#include "gathering_game_art.hpp"
#include "native_animation.hpp"
#include "texture_pack.hpp"
#include "mhf/psp/abi.hpp"
#include "mhf/psp/frame_dump.hpp"
#include "mhf/psp/generated.hpp"
#include "mhf/psp/host.hpp"
#include "mhf/psp/runtime.hpp"
#include "iso9660.hpp"
#include "key_quests.hpp"
#include "param_sfo.hpp"

#include "host/keymap.hpp"
#include "host/padmap.hpp"
#include "guild_scaling.hpp"

#if !__has_include("mhfu_region_data.hpp")
#error "mhfu_region_data.hpp is missing from MHF_MHFU_GENERATED: re-run games/mhfu/tools/prepare.py"
#endif
#include "mhfu_region_data.hpp" // generated from this release's regions/<disc>/symbols.toml [data]
#include "carve_invulnerability.hpp"
#include "combo_books.hpp"
#include "damage_numbers.hpp"
#include "infinite_consumables.hpp"
#include "item_loadouts.hpp"
#include "monster_tracker.hpp"
#include "quest_autoclear.hpp"
#include "quest_player.hpp"
#include "quest_timer_skip.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <functional>

#if defined(MHF_HAS_FRONTEND)
#include "frame_matching.hpp"
#include "horn_songs.hpp"
#include "overlay/painter.hpp"
#include "psp_frontend.hpp"
#include "shadow_textures.hpp"
#include "material_hashes.inc"
#include "sharpness.hpp"
#endif
#include <cstdlib>
#include <cstring>
#include <exception>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The PSP's system languages, by the value sceUtilityGetSystemParamInt(8) reports for each.
constexpr std::pair<std::string_view, int> kLanguages[] = {
    {"jp", 0}, {"en", 1}, {"fr", 2}, {"es", 3}, {"de", 4}, {"it", 5},
};

// Where the boot's language screen waits: the region map's data entry (`mh_language_screen_stage` in its
// symbols.toml), generated into mhfu_region_data.hpp. Never a number here — the same address means something else in
// another build, so pressing at it there could answer the wrong screen. A release whose map does not name it (the
// Japanese one, single-language and with no such screen) only gets the language preselected, with no press at all.
constexpr std::optional<std::uint32_t> kLanguageScreenStageAddress =
    mhf::psp::generated::mhfu_region_data::mh_language_screen_stage;
constexpr std::uint32_t kLanguageScreenStageValue = 7u;

namespace mhf::psp::generated {
std::span<const Program *const> mhfu_programs();
}

namespace {

using mhf::psp::Context;
using mhf::psp::Runtime;
namespace region = mhf::psp::generated::mhfu_region_data;
mhf::mhfu::Gathering g_gathering;
void on_gathering_update(Runtime &rt, Context &ctx) {
    static const bool trace = std::getenv("MHF_PACE_TRACE") != nullptr;
    static std::uint64_t count = 0;
    if (trace) {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        std::fprintf(stderr, "[mhfu][gameplay] update=%llu host_us=%lld\n",
            static_cast<unsigned long long>(++count),
            static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(now).count()));
    }
    g_gathering.update(rt, ctx);
}
bool preserve_modern_carving_action(Runtime &rt, Context &ctx) { return g_gathering.preserve_action(rt, ctx); }
void choose_modern_carving_pose(Runtime &rt, Context &ctx) { g_gathering.choose_crouched_pose(rt, ctx); }
bool modern_carving_animation_sample(Runtime &rt, Context &ctx) { g_gathering.animation_sample(rt, ctx); return false; }
bool modern_carving_animation_update(Runtime &rt, Context &ctx) { g_gathering.animation_update(rt, ctx); return false; }

constexpr mhf::mhfu::CarveInvulnerabilitySymbols kCarveInvulnSymbols{
    region::mh_quest_manager, region::mh_game_sys, region::mh_player_manager};
constexpr bool kCarveInvulnMapped = kCarveInvulnSymbols.complete();
std::atomic<bool> g_invulnerable_carve_quest{false};
bool filter_carve_invuln_damage(Runtime &rt, Context &ctx) {
    return mhf::mhfu::filter_post_quest_carve_damage(rt.memory(), kCarveInvulnSymbols, ctx.gpr[4],
                                                     g_invulnerable_carve_quest.load(std::memory_order_relaxed));
}
bool filter_carve_invuln_roar_wind(Runtime &rt, Context &ctx) {
    return mhf::mhfu::filter_post_quest_carve_roar_wind(rt.memory(), kCarveInvulnSymbols, ctx.gpr[4],
                                                        g_invulnerable_carve_quest.load(std::memory_order_relaxed));
}

bool g_log_overlays = true;
std::atomic<bool> g_key_quest_markers{false};
mhf::mhfu::KeyQuestMarkers g_quest_markers;

void on_quest_markers_begin(Runtime &, Context &) { g_quest_markers.begin(); }
void on_quest_markers_end(Runtime &, Context &) { g_quest_markers.end(); }

// At the title draw, s4 is the selected quest's fixed header, s2 the panel layout, a2 the title's y. The same call
// site and registers in all four region maps. Detection reads only; the original title draw runs unchanged.
void on_quest_markers_title(Runtime &rt, Context &ctx) {
    if (g_key_quest_markers) g_quest_markers.capture(rt.memory(), ctx.gpr[20], ctx.gpr[18], static_cast<std::int16_t>(ctx.gpr[6]));
}

// The "0" the element value formats print after the value, for every language a release can load; each release maps
// its own languages. The chosen language's menu text is loaded at run time, each language at its own place, so only
// that language's entries hold the formats.
constexpr std::optional<std::uint32_t> kElementValueFormatZeros[] = {
    region::mh_element_value_format_zero_en, region::mh_dual_element_value_zero_en,
    region::mh_element_value_format_zero_fr, region::mh_dual_element_value_zero_fr,
    region::mh_element_value_format_zero_de, region::mh_dual_element_value_zero_de,
    region::mh_element_value_format_zero_es, region::mh_dual_element_value_zero_es,
    region::mh_element_value_format_zero_it, region::mh_dual_element_value_zero_it,
    region::mh_element_value_format_zero_ja, region::mh_dual_element_value_zero_ja,
};

// --true-weapon-values needs the multipliers and the formats of at least one language; a release without them does not
// offer it.
// The FUComplete program (MHF_MHFU_PROGRAM_NAME mhfu-fuc): its own options replace true weapon values, and it rewrites
// the camera function the analog camera's call patches are in (they do not run there).
#if defined(MHF_MHFU_FUC) && MHF_MHFU_FUC
constexpr bool kFucomplete = true;
#else
constexpr bool kFucomplete = false;
#endif

constexpr std::uint64_t world_draw_tag(std::uint32_t object, std::uint32_t target) {
    return target ? (static_cast<std::uint64_t>(target) << 32u) | object : 0u;
}

#if defined(MHF_HAS_FRONTEND)
void finish_render_actor_pose(std::uint64_t source, std::uint64_t draw_tag);
#endif

struct WorldDrawScope {
    std::uint32_t begin{}, object{}, target{};
    std::uint64_t source{};
    unsigned hunter_palette_groups{}, other_palette_groups{};
    struct PaletteModel {
        std::uint32_t model, caller;
        unsigned groups;
        unsigned slot, uploads, bound;
    };
    std::array<PaletteModel, 8> other_palette_models{};
} g_world_draw_scope;

void on_world_draw_begin(Runtime &rt, Context &ctx) {
    if (!region::mh_world_command_cursor) return;
    auto &scope = g_world_draw_scope;
    scope = {};
    const auto &memory = rt.memory();
    const auto vtable = ctx.gpr[25];
    if (!vtable || !ctx.gpr[19] || !memory.contains(vtable, 16u)) return;
    scope = {memory.load32(*region::mh_world_command_cursor) & 0x0FFFFFFFu, ctx.gpr[19],
             memory.load32(vtable + 12u), mhf::psp::display_state(rt).frames + 1u};
}

void on_world_draw_end(Runtime &rt, Context &ctx) {
    const auto scope = std::exchange(g_world_draw_scope, WorldDrawScope{});
    if (!scope.begin || !scope.target || scope.object != ctx.gpr[19] ||
        !region::mh_world_command_cursor || !region::mh_world_list_enqueue_caller) return;
    const auto end = rt.memory().load32(*region::mh_world_command_cursor) & 0x0FFFFFFFu;
    if (end <= scope.begin || !rt.memory().contains(scope.begin, end - scope.begin)) return;
    mhf::psp::tag_gpu_draw_commands(rt, scope.source, *region::mh_world_list_enqueue_caller,
                                   scope.begin, end, world_draw_tag(scope.object, scope.target));
#if defined(MHF_HAS_FRONTEND)
    finish_render_actor_pose(scope.source, world_draw_tag(scope.object, scope.target));
#endif
    if (scope.source % 30u == 29u && (scope.hunter_palette_groups || scope.other_palette_groups)) {
        static const bool trace = [] {
            const auto *v = std::getenv("MHF_PACE_TRACE");
            return v && v[0] == '1';
        }();
        if (trace) {
            std::fprintf(stderr, "[mhfu][native-actor-palette-groups] source=%llu hunter=%u other=%u\n",
                         static_cast<unsigned long long>(scope.source), scope.hunter_palette_groups,
                         scope.other_palette_groups);
            for (const auto &model : scope.other_palette_models) {
                if (!model.groups) break;
                std::fprintf(stderr, "[mhfu][native-actor-palette-model] source=%llu model=%08x caller=%08x groups=%u "
                                     "slot=%u uploads=%u bound=%u\n",
                             static_cast<unsigned long long>(scope.source), model.model, model.caller, model.groups,
                             model.slot, model.uploads, model.bound);
            }
        }
    }
}

constexpr bool kTrueWeaponValuesMapped =
    region::mh_attack_display_multipliers &&
    std::ranges::any_of(kElementValueFormatZeros,
                        [](const std::optional<std::uint32_t> &zero) { return zero.has_value(); });

// True when the byte at `zero` is the "0" that ends a "%<digit>d0" format: the loaded language's text is there, not
// another language's (and not one this function already cut short). The "0" must be the format's last character, so
// cutting it never drops more text.
bool is_value_format_zero(const psprecomp::GuestMemory &memory, std::uint32_t zero) {
    const std::uint8_t width = memory.load8(zero - 2u);
    return memory.load8(zero - 3u) == '%' && width >= '0' && width <= '9' && memory.load8(zero - 1u) == 'd' &&
           memory.load8(zero) == '0' && memory.load8(zero + 1u) == 0;
}

// Menus show a weapon's attack multiplied by its class's display multiplier / 100, and print a "0" after element
// values; damage uses the stored values. Writing 100 into every multiplier and ending the format text before that "0"
// shows the stored values. Done on every host poll: the game loads the format text after start-up and again when the
// player changes the language.
// The in-game menu turns it on and off while playing: off puts the game's multipliers back (read when the executable
// is loaded) and the "0" this cut, when the format text it cut is still there.
constexpr std::uint32_t kWeaponClasses = 11;
std::atomic<bool> g_true_weapon_values{false};
std::array<std::uint32_t, kWeaponClasses> g_display_multipliers{}; // the game's own, from the executable
bool g_true_values_shown = false;                                   // the multipliers hold 100 now

void read_display_multipliers([[maybe_unused]] Runtime &rt) {
    if constexpr (kTrueWeaponValuesMapped) {
        for (std::uint32_t i = 0; i < kWeaponClasses; ++i) {
            g_display_multipliers[i] = rt.memory().load32(*region::mh_attack_display_multipliers + i * 4u);
        }
    }
}

// True when the format at `zero` is one this cut short: "%<digit>d" then the end of the text where the "0" was.
bool is_cut_value_format(const psprecomp::GuestMemory &memory, std::uint32_t zero) {
    const std::uint8_t width = memory.load8(zero - 2u);
    return memory.load8(zero - 3u) == '%' && width >= '0' && width <= '9' && memory.load8(zero - 1u) == 'd' &&
           memory.load8(zero) == 0 && memory.load8(zero + 1u) == 0;
}

void show_true_weapon_values([[maybe_unused]] Runtime &rt) {
    if constexpr (kTrueWeaponValuesMapped) {
        const bool on = g_true_weapon_values.load();
        if (!on && !g_true_values_shown) return;
        for (std::uint32_t i = 0; i < kWeaponClasses; ++i) {
            rt.memory().store32(*region::mh_attack_display_multipliers + i * 4u, on ? 100u : g_display_multipliers[i]);
        }
        for (const auto &zero : kElementValueFormatZeros) {
            if (!zero) continue;
            if (on && is_value_format_zero(rt.memory(), *zero)) rt.memory().store8(*zero, std::uint8_t{0});
            if (!on && is_cut_value_format(rt.memory(), *zero)) rt.memory().store8(*zero, std::uint8_t{'0'});
        }
        g_true_values_shown = on;
    }
}

// Scripted input for unattended runs: "12.5:cross,15:start" presses each button for 150 ms at that time;
// "20:sup/3" holds the analog stick up (sup, sdown, sleft, sright) or a button for 3 seconds.
struct ScriptedPress {
    double at_seconds;
    std::uint32_t buttons;
    double duration = 0.15;
    int stick_x = 0, stick_y = 0;
};

std::vector<ScriptedPress> parse_input_script(const std::string &text) {
    static const std::pair<const char *, std::uint32_t> names[] = {
        {"cross", mhf::psp::buttons::kCross}, {"circle", mhf::psp::buttons::kCircle},
        {"square", mhf::psp::buttons::kSquare}, {"triangle", mhf::psp::buttons::kTriangle},
        {"start", mhf::psp::buttons::kStart}, {"select", mhf::psp::buttons::kSelect},
        {"up", mhf::psp::buttons::kUp}, {"down", mhf::psp::buttons::kDown},
        {"left", mhf::psp::buttons::kLeft}, {"right", mhf::psp::buttons::kRight},
        {"l", mhf::psp::buttons::kLTrigger}, {"r", mhf::psp::buttons::kRTrigger},
    };
    std::vector<ScriptedPress> out;
    std::size_t start = 0;
    while (start < text.size()) {
        const auto comma = text.find(',', start);
        const std::string item = text.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        const auto colon = item.find(':');
        if (colon != std::string::npos) {
            std::string name = item.substr(colon + 1);
            double duration = 0.15;
            if (const auto slash = name.find('/'); slash != std::string::npos) {
                duration = std::stod(name.substr(slash + 1));
                name.resize(slash);
            }
            const double at = std::stod(item.substr(0, colon));
            for (const auto &[n, bit] : names) {
                if (name == n) out.push_back({at, bit, duration});
            }
            if (name == "sup") out.push_back({at, 0, duration, 0, -127});
            if (name == "sdown") out.push_back({at, 0, duration, 0, 127});
            if (name == "sleft") out.push_back({at, 0, duration, -127, 0});
            if (name == "sright") out.push_back({at, 0, duration, 127, 0});
        }
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

// Hook on mh_overlay_prepare(image, size): the overlay image (header included) is already in guest memory and its
// static initializers are about to run, so its recompiled code must become the active one for its region now.
void on_overlay_prepare(Runtime &rt, Context &ctx) {
    g_quest_markers.clear();
    const std::uint32_t image = ctx.gpr[4];
    const auto overlay_id = static_cast<std::int32_t>(rt.memory().load32(image + 4));
    const bool ok = rt.activate_overlay(overlay_id);
    if (g_log_overlays || !ok) {
        std::fprintf(stderr, "[mhfu] overlay %d %s at %08X\n", overlay_id, ok ? "activated" : "UNKNOWN", image);
    }
}

// --fast-supply-box. Taking an item out of the supply box sets a cooldown in the Player to 30 frames, and the box ignores
// every button until mh_supply_box_update has counted it down to 0. The offset is the same in the three releases.
constexpr std::uint32_t kPlayerSupplyBoxCooldown = 0x55E; // u8, frames
constexpr std::uint8_t kFastSupplyBoxFrames = 2;          // what is left of it: the box takes the next button 2 frames later

// Hook on mh_supply_box_update(?, Player*), before the game counts the cooldown down.
std::atomic<bool> g_fast_supply_box{false}; // the in-game menu turns it on and off while playing

// --guild-quest-scaling. Scales large-monster HP and part-stagger thresholds in Guild Hall and Guild Event quests
// according to the active human hunter count (1P/2P/3P/4P), anchored at vanilla's 2-player baseline.
constexpr mhf::mhfu::GuildScalingSymbols kGuildScalingSymbols{
    region::mh_quest_manager, region::mh_player_manager, region::mh_enemy_species_table};
constexpr bool kGuildScalingMapped = kGuildScalingSymbols.valid();
std::atomic<bool> g_guild_quest_scaling{false};
mhf::mhfu::GuildQuestScaling g_guild_scaling{kGuildScalingSymbols};
// --quest-autoclear: hold L + R + Select for 2 seconds during an active quest (game_task.ovl) to mark the quest's
// required objectives complete (quest_autoclear.hpp).
constexpr bool kQuestAutoclearMapped =
    region::mh_quest_manager.has_value() && region::mh_game_sys.has_value() && region::mh_horn_songs.has_value();
std::atomic<bool> g_quest_autoclear{false};

bool overlay_ends_with(const Runtime &rt, std::uint32_t address, std::string_view suffix) {
    const mhf::psp::Program *overlay = rt.active_overlay_at(address);
    return overlay != nullptr && std::string_view(overlay->name).ends_with(suffix);
}

bool quest_overlay_at(const Runtime &rt, std::uint32_t address) {
    return overlay_ends_with(rt, address, "_ovl_game_task");
}

#if defined(MHF_HAS_FRONTEND)
constexpr bool kSharpnessMapped = region::mh_game_sys && region::mh_player_manager && region::mh_cockpit &&
                                 region::mh_blademaster_weapons && region::mh_weapon_model_classes &&
                                 region::mh_sharpness_class_rows && region::mh_sharpness_rows && region::mh_horn_songs;
constexpr mhf::mhfu::SharpnessSymbols kSharpnessSymbols{
    region::mh_game_sys.value_or(0), region::mh_player_manager.value_or(0), region::mh_cockpit.value_or(0),
    region::mh_blademaster_weapons.value_or(0), region::mh_weapon_model_classes.value_or(0),
    region::mh_sharpness_class_rows.value_or(0), region::mh_sharpness_rows.value_or(0)};
constexpr const char *kSharpnessDraws[] = {"mh_sharpness_sword", "mh_sharpness_glow"};

mhf::psp::Frontend *g_sharpness_frontend = nullptr;
bool g_better_sharpness = false;

bool replace_sharpness_draw(Runtime &rt, Context &) {
    return g_better_sharpness && g_sharpness_frontend != nullptr && g_sharpness_frontend->hud_bar_visible() &&
           mhf::mhfu::read_sharpness(rt.memory(), kSharpnessSymbols).has_value();
}

mhf::overlay::HudBar sharpness_bar(const mhf::mhfu::Sharpness &gauge) {
    constexpr std::array<std::array<float, 3>, 7> colors{{
        {0.91f, 0.16f, 0.14f}, {1.0f, 0.49f, 0.15f}, {0.98f, 0.85f, 0.22f}, {0.24f, 0.82f, 0.32f},
        {0.27f, 0.54f, 0.96f}, {0.94f, 0.95f, 0.98f}, {0.72f, 0.38f, 0.94f},
    }};
    // At the stock sword's origin, below the stamina bar.
    const float units = static_cast<float>(gauge.maximum);
    mhf::overlay::HudBar bar{60.0f, 31.0f, 44.0f, 12.0f, static_cast<float>(gauge.current) / units, {}};
    bar.segments.reserve(colors.size());
    for (std::size_t i = 0; i < colors.size(); ++i) {
        bar.segments.push_back({static_cast<float>(gauge.ends[i]) / units, colors[i]});
    }
    return bar;
}
#endif

void on_enemy_hp_begin(Runtime &, [[maybe_unused]] Context &ctx) {
    if constexpr (kGuildScalingMapped) g_guild_scaling.on_enemy_hp_begin(ctx.gpr[4]);
}

void on_enemy_hp_computed([[maybe_unused]] Runtime &rt, [[maybe_unused]] Context &ctx) {
    if constexpr (kGuildScalingMapped) {
        ctx.fpr[0] = g_guild_scaling.on_enemy_hp_computed(rt.memory(), static_cast<std::uint8_t>(ctx.gpr[6]),
                                                          ctx.fpr[0], g_guild_quest_scaling.load());
    }
}

void on_enemy_stagger_store([[maybe_unused]] Runtime &rt, [[maybe_unused]] Context &ctx) {
    if constexpr (kGuildScalingMapped) {
        const std::int16_t scaled = g_guild_scaling.on_enemy_stagger_store(
            rt.memory(), ctx.gpr[18], static_cast<std::uint8_t>(ctx.gpr[7]), ctx.gpr[17],
            static_cast<std::int16_t>(ctx.gpr[3]), g_guild_quest_scaling.load());
        ctx.set_gpr(3, static_cast<std::uint32_t>(static_cast<std::uint16_t>(scaled)));
    }
}

void update_guild_quest_scaling([[maybe_unused]] Runtime &rt) {
    if constexpr (kGuildScalingMapped) {
        if (!quest_overlay_at(rt, *region::mh_enemy_species_table)) {
            g_guild_scaling.clear();
            return;
        }
        g_guild_scaling.sync(rt.memory(), g_guild_quest_scaling.load());
    }
}

// The game's wait for its draw-done flag (region map mh_draw_wait): it reads the flag in a loop until an interrupt (a
// finished display list) sets it, which kept a core busy for as long as the drawing took and slowed busy scenes on
// machines with few cores, the projected shadows most. Hooked at its start: the host sleeps until an interrupt may be
// due, services it (the guest thread it wakes may set the flag) and looks again; the game's own loop then finds the
// flag set and returns.
void sample_mist_ground(Runtime &rt, const Context &ctx);
constexpr bool kDrawWaitMapped = region::mh_draw_done.has_value();
void on_draw_wait([[maybe_unused]] Runtime &rt, Context &ctx) {
    if constexpr (kFucomplete) sample_mist_ground(rt, ctx);
    if constexpr (kDrawWaitMapped) {
        while (rt.memory().load8(*region::mh_draw_done) == 0) {
            mhf::psp::abi::wait_for_interrupt();
            mhf::psp::abi::service_interrupts(rt);
        }
    }
}

void on_supply_box_update(Runtime &rt, Context &ctx) {
    if (!g_fast_supply_box.load()) return;
    const std::uint32_t cooldown = ctx.gpr[5] + kPlayerSupplyBoxCooldown;
    if (rt.memory().contains(cooldown) && rt.memory().load8(cooldown) > kFastSupplyBoxFrames) {
        rt.memory().store8(cooldown, kFastSupplyBoxFrames);
    }
}

// --smithy-browse. The smithy's lists ignore the d-pad while the R panel (the materials) or the Info panel is open; the
// region map's [patches] take those tests away, so the cursor moves under the panel. The R panel reads the item under
// the cursor every frame, but the Info panel is built once, when the player opens it: after a move it is built again.
constexpr const char *kSmithyBrowsePatches[] = {
    "mh_smithy_create_requires_blocks_up_down",  "mh_smithy_create_requires_blocks_paging",
    "mh_smithy_create_info_blocks_up_down",      "mh_smithy_improve_requires_blocks_up_down",
    "mh_smithy_improve_info_blocks_up_down",     "mh_smithy_decoration_requires_blocks_up_down",
    "mh_smithy_decoration_requires_blocks_paging",
};
constexpr bool kSmithyBrowseMapped = region::mh_smithy_create_info_setup && region::mh_smithy_improve_info_setup;
constexpr std::uint32_t kSmithyListInfoLevel = 0x22; // u8 in the list: 0 the list alone, 1 Info, 2 its skill page
constexpr std::uint32_t kSmithyListCursor = 0x3C;    // s16 in the list: the highlighted row
constexpr std::uint32_t kSmithyListInfoPage = 0x36;  // s16 in the list: the Info page shown (left/right)
constexpr std::uint32_t kSmithyListInfoPages = 0x38; // u8 in the list: how many pages Info has, set when it is built

struct SmithyInfoState {
    std::uint32_t list = 0;
    std::int16_t cursor = 0;
};
SmithyInfoState g_smithy_create_info, g_smithy_improve_info;

// The hooked smithy functions start functions in other overlays too: only the village overlay's are the smithy's.
bool village_overlay_at(const Runtime &rt, std::uint32_t address) {
    return overlay_ends_with(rt, address, "_ovl_lobby_task");
}

// When Info is open and the cursor has moved since the panel was built, build it again with the game's own function
// `setup`, on the page the player was reading (the game builds it on the first page).
void refresh_smithy_info(Runtime &rt, Context &ctx, std::uint32_t list, std::uint32_t setup, SmithyInfoState &seen) {
    psprecomp::GuestMemory &memory = rt.memory();
    const auto cursor = static_cast<std::int16_t>(memory.load16(list + kSmithyListCursor));
    if (memory.load8(list + kSmithyListInfoLevel) == 0 || list != seen.list) {
        seen = {list, cursor};
        return;
    }
    if (cursor == seen.cursor) return;
    seen.cursor = cursor;
    const std::uint16_t page = memory.load16(list + kSmithyListInfoPage);
    Context call = ctx;
    rt.call(call, setup);
    if (page < memory.load8(list + kSmithyListInfoPages)) memory.store16(list + kSmithyListInfoPage, page);
}

// --smithy-layout (needs --smithy-browse). While Info is open: Info in the left column, where the weapon model, its box,
// the question box and the help bar were (all moved off screen; the model is drawn into an empty rectangle); the list
// stays visible on the right (a patch), with the materials panel under it without its item header (both panels are
// drawn: on_smithy_panel_draw); left/right pages the list (a patch) and the left stick turns Info's pages. Everything
// is the game's own tables, changed when Info opens and put back when it closes.
constexpr const char *kSmithyLayoutPatches[] = {"mh_smithy_list_hidden_with_info",
                                                "mh_smithy_create_info_takes_left_right"};
constexpr bool kSmithyLayoutMapped = kSmithyBrowseMapped && region::mh_smithy_panel_layout &&
                                     region::mh_smithy_side_layout && region::mh_smithy_question_box &&
                                     region::mh_smithy_skill_info_hint && region::mh_smithy_model_scissor &&
                                     region::mh_smithy_panel_draw_entry && region::mh_pad_input;
constexpr std::uint32_t kSmithyListFlags = 0x4C;        // u32 in the list: 0x20 while the materials panel is open
constexpr std::uint32_t kSmithyMaterialsOpen = 0x20u;
bool g_smithy_layout = false;

struct SmithyLayoutWrite {
    std::uint32_t address;
    std::uint16_t value;
};

std::vector<SmithyLayoutWrite> smithy_layout_writes() {
    if constexpr (!kSmithyLayoutMapped) {
        return {};
    } else {
        constexpr std::uint16_t kOffScreen = 600; // x past the 480-pixel screen
        const std::uint32_t panel = *region::mh_smithy_panel_layout, side = *region::mh_smithy_side_layout;
        const std::uint32_t question = *region::mh_smithy_question_box, hint = *region::mh_smithy_skill_info_hint;
        const std::uint32_t model = *region::mh_smithy_model_scissor;
        const auto pair = [](std::uint32_t table, std::uint32_t entry) { return table + entry * 4u; };
        return {
            {pair(panel, 10), 0},              // Info: the left column
            {pair(panel, 11) + 2, 180},        // materials: under the list's last row...
            {pair(panel, 12) + 2, 76},         // ...down to the list's bottom frame
            {pair(panel, 13), kOffScreen},     // materials: no item icon...
            {pair(panel, 14), kOffScreen},     // ...nor name
            {pair(panel, 15) + 2, 6},          // the first material row at the top
            {pair(panel, 17), 0},              // the list is not darkened under the materials
            {pair(panel, 17) + 2, 0},
            {pair(side, 0), kOffScreen},       // the weapon model's box
            {pair(side, 2), kOffScreen},       // the text in it (the Japanese release shows the model on SELECT)
            {pair(side, 3), kOffScreen},       // the help bar (zoom, turn the model)
            {question, kOffScreen},            // the question box...
            {question + 0xCu, kOffScreen},     // ...and its text
            {hint, 460},                       // the Skill Info hint ends under the list's right edge
            {hint + 2, 257},
            {model, 1},                        // the weapon model is drawn into an empty rectangle
            {model + 2, 1},
            {model + 4, 0},
            {model + 6, 0},
        };
    }
}

struct SmithyLayoutState {
    bool applied = false;
    std::vector<std::uint16_t> saved;
    bool stick_armed = true;
};
SmithyLayoutState g_smithy_layout_state;

void update_smithy_layout(Runtime &rt, bool info_open) {
    static const std::vector<SmithyLayoutWrite> writes = smithy_layout_writes();
    psprecomp::GuestMemory &memory = rt.memory();
    SmithyLayoutState &state = g_smithy_layout_state;
    if (info_open && !state.applied) {
        state.saved.clear();
        for (const auto &w : writes) {
            if (!memory.contains(w.address, 2)) return;
            state.saved.push_back(memory.load16(w.address));
        }
        for (const auto &w : writes) memory.store16(w.address, w.value);
        state.applied = true;
    } else if (!info_open && state.applied) {
        // Put the game's values back, unless the overlay was loaded again meanwhile (then they are fresh already).
        const bool ours = std::ranges::all_of(writes, [&](const SmithyLayoutWrite &w) {
            return memory.load16(w.address) == w.value;
        });
        if (ours) {
            for (std::size_t i = 0; i < writes.size(); ++i) memory.store16(writes[i].address, state.saved[i]);
        }
        state.applied = false;
    }
}

// The left stick turns Info's pages, one per push (the d-pad's left/right pages the list).
void page_smithy_info_with_stick(Runtime &rt, std::uint32_t list) {
    const int x = static_cast<int>(mhf::psp::controller_state(rt).lx) - 128;
    SmithyLayoutState &state = g_smithy_layout_state;
    if (std::abs(x) < 40) {
        state.stick_armed = true;
        return;
    }
    if (!state.stick_armed || std::abs(x) < 80) return;
    state.stick_armed = false;
    psprecomp::GuestMemory &memory = rt.memory();
    const unsigned pages = memory.load8(list + kSmithyListInfoPages);
    if (pages < 2) return;
    const unsigned page = memory.load16(list + kSmithyListInfoPage) % pages;
    memory.store16(list + kSmithyListInfoPage, static_cast<std::uint16_t>(x > 0 ? (page + 1) % pages : (page + pages - 1) % pages));
}

// On entry to a smithy list's per-frame function (List* in a0).
void on_smithy_list_update(Runtime &rt, Context &ctx, std::uint32_t setup, SmithyInfoState &seen) {
    if (!village_overlay_at(rt, setup)) return;
    const std::uint32_t list = ctx.gpr[4];
    if (!rt.memory().contains(list, kSmithyListFlags + 4)) return;
    refresh_smithy_info(rt, ctx, list, setup, seen);
    if (!g_smithy_layout) return;
    // Info only: its skill page (X again) keeps the game's own layout.
    const bool info_open = rt.memory().load8(list + kSmithyListInfoLevel) == 1;
    update_smithy_layout(rt, info_open);
    if (info_open) page_smithy_info_with_stick(rt, list);
}

void on_smithy_create_list_update(Runtime &rt, Context &ctx) {
    if constexpr (kSmithyBrowseMapped) on_smithy_list_update(rt, ctx, *region::mh_smithy_create_info_setup, g_smithy_create_info);
}

void on_smithy_improve_list_update(Runtime &rt, Context &ctx) {
    if constexpr (kSmithyBrowseMapped) on_smithy_list_update(rt, ctx, *region::mh_smithy_improve_info_setup, g_smithy_improve_info);
}

// Hook on mh_smithy_model_update(Model*): the left stick turns Info's pages while the layout is on, so the hidden weapon
// model must not turn with it (it would come back turned): the stick reads as centred for the model.
void on_smithy_model_update(Runtime &rt, Context &) {
    if constexpr (kSmithyLayoutMapped) {
        if (!g_smithy_layout_state.applied || !village_overlay_at(rt, *region::mh_smithy_panel_layout)) return;
        psprecomp::GuestMemory &memory = rt.memory();
        const std::uint32_t pad = memory.load32(*region::mh_pad_input);
        if (!memory.contains(pad, 5)) return;
        memory.store8(pad + 2, std::uint8_t{0});
        memory.store8(pad + 4, std::uint8_t{0});
    } else {
        (void)rt;
    }
}

// Hook on mh_smithy_panel_draw(List*): the game draws the materials panel or Info, never both. With the layout on and
// Info open, draw the materials first (the same function with the materials flag set for the call), then let it draw
// Info as usual.
void on_smithy_panel_draw(Runtime &rt, Context &ctx) {
    static bool drawing_materials = false;
    if constexpr (kSmithyLayoutMapped) {
        if (drawing_materials || !g_smithy_layout_state.applied) return;
        if (!village_overlay_at(rt, *region::mh_smithy_panel_layout)) return;
        const std::uint32_t list = ctx.gpr[4];
        psprecomp::GuestMemory &memory = rt.memory();
        if (!memory.contains(list, kSmithyListFlags + 4) || memory.load8(list + kSmithyListInfoLevel) != 1) return;
        const std::uint32_t flags = memory.load32(list + kSmithyListFlags);
        if ((flags & kSmithyMaterialsOpen) != 0) return;
        memory.store32(list + kSmithyListFlags, flags | kSmithyMaterialsOpen);
        drawing_materials = true;
        Context call = ctx;
        rt.call(call, *region::mh_smithy_panel_draw_entry);
        drawing_materials = false;
        memory.store32(list + kSmithyListFlags, flags);
    } else {
        (void)rt;
        (void)ctx;
    }
}

// --analog-camera. The game turns its camera with the d-pad by a fixed amount per frame and tilts it in five steps (a
// level 0-4 that picks one of five presets: where the eye sits and what it looks at). The region map's call patches
// run inside that d-pad code, so the right stick turns and tilts the camera by how far it is pushed exactly where the
// d-pad works. The offsets are the camera's (s4) and its tilt state's (s0) in that code. With --mouse-camera the mouse
// turns and tilts it the same way, its motion in a frame standing for a push (kMousePixelsPerPush).
constexpr int kRegV0 = 2, kRegV1 = 3, kRegA0 = 4, kRegA1 = 5, kRegS0 = 16, kRegS4 = 20, kRegS5 = 21, kRegSp = 29;
constexpr std::uint32_t kCameraYaw = 0x80;          // s16 in the camera: horizontal yaw angle

// General QoL state (live-toggled from Esc > QoL or enabled from the launcher/CLI).
std::atomic<bool> g_skip_quest_clear_timer{false};
std::atomic<bool> g_item_pouch_loadouts{false};
std::atomic<bool> g_capturable_indicator{false};
std::atomic<bool> g_quest_start_tracker{false};
std::atomic<bool> g_infinite_whetstone{false};
std::atomic<bool> g_damage_numbers_enabled{false};
std::atomic<bool> g_combo_books_from_box{false};
std::atomic<bool> g_infinite_paintballs{false};

std::atomic<std::uint16_t> g_camera_yaw{0};
std::atomic<bool> g_camera_yaw_valid{false};
mhf::mhfu::QuestTimerSkip g_quest_timer_skip{{region::mh_quest_manager, region::mh_game_sys}};
mhf::mhfu::InfiniteConsumables g_infinite_consumables{{region::mh_game_sys}};
mhf::mhfu::ItemLoadouts g_item_loadouts{
    {region::mh_game_sys, region::mh_resource_manager, region::mh_blademaster_weapons, region::mh_weapon_model_classes,
     region::mh_item_table}};
mhf::mhfu::MonsterTracker g_monster_tracker{
    {region::mh_game_sys, region::mh_player_manager, region::mh_enemy_manager, region::mh_enemy_species_table,
     region::mh_quest_manager}};
mhf::mhfu::DamageNumbers g_damage_numbers;

struct SemanticHitFlash {
    std::array<float, 3> world_pos{};
    std::array<float, 3> color{1.0f, 0.85f, 0.55f};
    float radius{120.0f};
    float peak_intensity{1.4f};
    std::uint64_t birth_us{0};
};
std::mutex g_hit_flash_mutex;
std::vector<SemanticHitFlash> g_hit_flashes;

std::array<float, 3> equipped_weapon_element_rgb(const psprecomp::GuestMemory &memory) noexcept {
    if constexpr (region::mh_game_sys.has_value() && region::mh_blademaster_weapons.has_value()) {
        const std::uint32_t gs = memory.load32(*region::mh_game_sys);
        if (gs != 0u && memory.contains(gs + 0x4C0u, 4u)) {
            const std::uint8_t wtype = memory.load8(gs + 0x4C1u);
            const std::uint16_t wid = memory.load16(gs + 0x4C2u);
            if (wtype == 5u && wid < 1150u) {
                const std::uint32_t entry = *region::mh_blademaster_weapons + static_cast<std::uint32_t>(wid) * 24u;
                if (memory.contains(entry, 24u)) {
                    // MHFU 24-byte BlademasterWeapon: +0x0E elem_id (1=Fire..5=Ice), +0x0F elem_val,
                    // +0x10 status_id (1=Poison, 2=Para, 3=Sleep), +0x11 status_val.
                    const std::uint8_t elem_id = memory.load8(entry + 0x0Eu);
                    const std::uint8_t elem_val = memory.load8(entry + 0x0Fu);
                    if (elem_val > 0u) {
                        switch (elem_id) {
                        case 1u: return {1.00f, 0.42f, 0.10f}; // Fire
                        case 2u: return {0.20f, 0.72f, 1.00f}; // Water
                        case 3u: return {0.45f, 0.85f, 1.00f}; // Thunder
                        case 4u: return {0.92f, 0.14f, 0.36f}; // Dragon
                        case 5u: return {0.60f, 0.92f, 1.00f}; // Ice
                        default: break;
                        }
                    }
                    const std::uint8_t stat_id = memory.load8(entry + 0x10u);
                    const std::uint8_t stat_val = memory.load8(entry + 0x11u);
                    if (stat_val > 0u) {
                        switch (stat_id) {
                        case 1u: return {0.72f, 0.22f, 0.96f}; // Poison
                        case 2u: return {1.00f, 0.88f, 0.18f}; // Paralysis
                        case 3u: return {0.45f, 0.84f, 0.94f}; // Sleep
                        default: break;
                        }
                    }
                }
            }
        }
    }
    return {1.00f, 0.84f, 0.56f}; // Physical spark
}

void on_combine_rate_done(Runtime &rt, Context &ctx) {
    ctx.gpr[kRegV0] = mhf::mhfu::apply_combo_books_rate(rt.memory(), {region::mh_game_sys}, ctx.gpr[kRegV0],
                                                        g_combo_books_from_box.load(std::memory_order_relaxed));
}

mhf::psp::CombatVfxKind equipped_weapon_vfx_kind(const psprecomp::GuestMemory &memory) noexcept {
    if constexpr (region::mh_game_sys.has_value() && region::mh_blademaster_weapons.has_value()) {
        const std::uint32_t gs = memory.load32(*region::mh_game_sys);
        if (gs != 0u && memory.contains(gs + 0x4C0u, 4u)) {
            const std::uint8_t wtype = memory.load8(gs + 0x4C1u);
            const std::uint16_t wid = memory.load16(gs + 0x4C2u);
            if (wtype == 5u && wid < 1150u) {
                const std::uint32_t entry = *region::mh_blademaster_weapons + static_cast<std::uint32_t>(wid) * 24u;
                if (memory.contains(entry, 24u)) {
                    const std::uint8_t elem_id = memory.load8(entry + 0x0Eu);
                    const std::uint8_t elem_val = memory.load8(entry + 0x0Fu);
                    if (elem_val > 0u && elem_id >= 1u && elem_id <= 5u) {
                        return static_cast<mhf::psp::CombatVfxKind>(elem_id);
                    }
                    const std::uint8_t stat_id = memory.load8(entry + 0x10u);
                    const std::uint8_t stat_val = memory.load8(entry + 0x11u);
                    if (stat_val > 0u && stat_id >= 1u && stat_id <= 3u) {
                        return static_cast<mhf::psp::CombatVfxKind>(5u + stat_id);
                    }
                }
            }
        }
    }
    return mhf::psp::CombatVfxKind::Physical;
}

struct TimedCombatHit {
    mhf::psp::SceneCombatHit hit{};
    std::uint64_t birth_us = 0u;
};
std::vector<mhf::psp::SceneSnowImpact> g_pending_snow_impacts;
std::vector<TimedCombatHit> g_pending_combat_hits;
std::uint32_t g_combat_hit_seq = 0u;

void on_enemy_damage_apply(Runtime &rt, Context &ctx) {
    const std::uint64_t now = rt.now_us();
    g_damage_numbers.on_enemy_damage_hook(rt.memory(), ctx.gpr[kRegS5], ctx.gpr[kRegSp], now,
                                          g_damage_numbers_enabled.load(std::memory_order_relaxed));
    // Always record a brief semantic hit-flash light & 120 Hz combat VFX burst for Vulkan.
    const std::uint32_t enemy_ptr = ctx.gpr[kRegS5];
    const std::uint32_t sp = ctx.gpr[kRegSp];
    const auto &mem = rt.memory();
    if (enemy_ptr >= 0x08000000u && mem.contains(enemy_ptr + 0x200u, 12u) && mem.contains(sp + 62u, 2u)) {
        const std::int16_t dmg = static_cast<std::int16_t>(mem.load16(sp + 62u));
        if (dmg > 0 && dmg < 10000) {
            float wx = 0.0f, wy = 0.0f, wz = 0.0f;
            const std::uint32_t rx = mem.load32(enemy_ptr + 0x200u);
            const std::uint32_t ry = mem.load32(enemy_ptr + 0x204u);
            const std::uint32_t rz = mem.load32(enemy_ptr + 0x208u);
            std::memcpy(&wx, &rx, 4);
            std::memcpy(&wy, &ry, 4);
            std::memcpy(&wz, &rz, 4);
            if (std::isfinite(wx) && std::isfinite(wy) && std::isfinite(wz)) {
                const auto elem_rgb = equipped_weapon_element_rgb(mem);
                const auto vfx_kind = equipped_weapon_vfx_kind(mem);
                const float strength = std::clamp(static_cast<float>(dmg) / 55.0f, 0.50f, 1.75f);
                SemanticHitFlash hf{};
                hf.world_pos = {wx, wy + 85.0f, wz};
                hf.color = elem_rgb;
                hf.radius = 280.0f + strength * 110.0f;
                hf.peak_intensity = 0.95f + strength * 0.75f;
                hf.birth_us = now;

                // Compute spray direction away from hunter and offset impact slightly toward hunter's weapon reach.
                float dx = 0.0f, dy = 0.25f, dz = 1.0f;
                float hit_x = wx, hit_y = wy + 85.0f, hit_z = wz;
                const auto ppos = g_monster_tracker.player_pos();
                if (std::all_of(ppos.begin(), ppos.end(), [](float v) { return std::isfinite(v); })) {
                    const float vx = wx - ppos[0];
                    const float vz = wz - ppos[2];
                    const float dlen = std::hypot(vx, vz);
                    if (dlen > 1.0f) {
                        dx = vx / dlen;
                        dz = vz / dlen;
                        const float pull = std::min(dlen * 0.35f, 45.0f);
                        hit_x -= dx * pull;
                        hit_z -= dz * pull;
                    }
                    hit_y = std::clamp(ppos[1] + 92.0f, wy + 35.0f, wy + 165.0f);
                }
                mhf::psp::SceneCombatHit chit{};
                chit.x = hit_x;
                chit.y = hit_y;
                chit.z = hit_z;
                chit.dir_x = dx;
                chit.dir_y = dy;
                chit.dir_z = dz;
                chit.strength = strength;
                chit.color[0] = elem_rgb[0];
                chit.color[1] = elem_rgb[1];
                chit.color[2] = elem_rgb[2];
                chit.kind = vfx_kind;
                chit.heavy_crit = (dmg >= 55);

                std::lock_guard<std::mutex> lock(g_hit_flash_mutex);
                if (g_hit_flashes.size() >= 12u) g_hit_flashes.erase(g_hit_flashes.begin());
                g_hit_flashes.push_back(hf);
                if (g_pending_snow_impacts.size() < mhf::psp::SceneCamera::kMaxSnowImpacts) {
                    const float imp_rad = std::clamp(44.0f + strength * 26.0f, 44.0f, 88.0f);
                    g_pending_snow_impacts.push_back({wx, wz, imp_rad, 1.0f});
                }
                if (g_pending_combat_hits.size() >= mhf::psp::SceneCamera::kMaxCombatHits) {
                    g_pending_combat_hits.erase(g_pending_combat_hits.begin());
                }
                chit.seq = ++g_combat_hit_seq;
                g_pending_combat_hits.push_back(TimedCombatHit{chit, now});
            }
        }
    }
}

void on_item_box_update(Runtime &rt, Context &ctx) {
    if (!g_item_pouch_loadouts.load(std::memory_order_relaxed)) return;
    // Only expose Hunter Loadouts on the root Item Box options menu (Put In / Take Out / Combine / Equip / Arrange / Sell)
    // while the menu is visible (box+56 == 0: root menu; box+96 != 0: Menu ON). Inside sub-menus (Put In / Take Out /
    // Change Equipment), hide the prompt and leave SELECT completely untouched for native sorting.
    const std::uint32_t box_obj = ctx.gpr[4];
    if (box_obj != 0u && rt.memory().contains(box_obj + 96u, 1u) &&
        rt.memory().load8(box_obj + 56u) == 0u && rt.memory().load8(box_obj + 96u) != 0u) {
        g_item_loadouts.mark_box_open(rt.now_us());
    }
}

void on_minimap_enemy_color(Runtime &, Context &ctx) {
    if (!g_capturable_indicator.load(std::memory_order_relaxed)) return;
    // Epilogue of minimap enemy icon color calculation: s0 (gpr[16]) = Enemy*, v0 (gpr[2]) = 0xAARRGGBB.
    if (g_monster_tracker.is_enemy_capturable(ctx.gpr[16])) {
        ctx.set_gpr(2, 0xFF00E8FFu); // bright cyan instead of pink
    }
}
constexpr std::uint32_t kCameraFov = 0x64;          // f32 in the camera: the field of view, set from the tilt level
constexpr std::uint32_t kCameraPresetTable = 0x6C;  // u32 in the camera: the presets (the area's own, or the default)
constexpr std::uint32_t kCameraPreset = 0x70;       // u32 in the camera: the preset the camera moves to
constexpr std::uint32_t kCameraButtons = 0x84;      // u16 in the camera: the buttons held, copied from the pad each frame
constexpr std::uint32_t kTiltLevel = 0x14;          // u8 in the tilt state: 0 (from above) to 4 (from below)
constexpr std::uint32_t kGameSysCameraSetting = 0x6ADE1; // u8 in GameSys: the camera setting, not 0 reverses the tilt
constexpr std::uint32_t kPresetSize = 0x20;         // 8 floats: the eye's offset (y, back) and the target's (y)
constexpr std::size_t kEyeY = 1, kEyeBack = 2, kTargetY = 5; // floats of a preset
constexpr float kFovLevel0 = std::bit_cast<float>(0x3F75BE0Bu); // the field of view the game sets at level 0 (55 degrees)
constexpr float kFovOther = std::bit_cast<float>(0x3F5F66F3u);  // and at levels 1-4 (50 degrees)
constexpr int kTiltLevels = 5;
// The stick tilts along a curve through the views of levels 0, 2, 3 and 4. Level 1 is a close-up: tilting through it
// would zoom in and out again, so the curve leaves it out (the d-pad still steps to it). Above the default view (level
// 2) the camera keeps that view's distance and field of view, so it only turns to look down: level 0's angle at the top.
constexpr std::array<int, 4> kTiltCurveLevels{0, 2, 3, 4};
constexpr float kStickDeadZone = 0.15f;
constexpr float kTiltPerFrame = 0.0384f; // radians at a full push (2.2 degrees): the whole range (about 62) in 28 frames
// The mouse's motion in one frame that counts as a full push of the stick, at 100% (pointer units), and the most a frame
// may count for (a fling past it turns no faster).
constexpr float kMousePixelsPerPush = 24.0f;
constexpr float kMouseMostPush = 8.0f;

// How far a stick axis is pushed past the dead zone, 0 to 1.
float stick_push(float axis) {
    const float push = (std::abs(axis) - kStickDeadZone) / (1.0f - kStickDeadZone);
    return std::clamp(push, 0.0f, 1.0f);
}

// The preset a tilt level picks: level 0 the table's sixth entry, levels 1-4 its second to fifth.
std::uint32_t tilt_preset(std::uint32_t table, int level) {
    return level == 0 ? table + 5u * kPresetSize : table + static_cast<std::uint32_t>(level) * kPresetSize;
}

// The eye's offset from what it looks at, and the angle it looks down at (negative: up).
struct CameraView {
    std::array<float, kPresetSize / 4> preset{};
    float fov{};
    [[nodiscard]] float rise() const { return preset[kEyeY] - preset[kTargetY]; }
    [[nodiscard]] float pitch() const { return std::atan2(rise(), preset[kEyeBack]); }
};

std::atomic<bool> g_analog_camera{false}; // --analog-camera, or the in-game menu while playing
std::atomic<float> g_turn_speed{1.0f};  // --analog-camera-turn-speed: a full push turns this many times as fast as the d-pad
std::atomic<float> g_tilt_speed{1.0f};  // --analog-camera-tilt-speed: scales kTiltPerFrame
std::atomic<bool> g_mouse_camera{false}; // --mouse-camera: the mouse turns and tilts the camera too (the analog camera's hooks)
std::atomic<float> g_mouse_speed{1.0f};  // --mouse-camera-speed: scales kMousePixelsPerPush's push
bool g_mouse_known = false;              // the mouse's motion has been read once
double g_mouse_last_x = 0.0, g_mouse_last_y = 0.0; // where its added-up motion stood at the last read
float g_mouse_dx = 0.0f, g_mouse_dy = 0.0f; // its motion this frame, 0 when the camera does not have the pad
float g_turn_rest = 0.0f;                // the part of a mouse turn too small for this frame, carried to the next
bool g_camera_has_pad = false; // the camera got the whole pad this frame (no menu or scene has it)
float g_turn_push = 0.0f;      // the stick's push for this frame's turn, 0 when the stick is not turning
bool g_tilt_known = false;
int g_tilt_level = 0;          // the level the tilt last saw or set: when the game's differs, the d-pad stepped
bool g_stick_tilted = false;   // the stick has tilted since that d-pad step: the curve holds the camera, not a level
float g_tilt_pitch = 0.0f;     // where on the curve, as the angle the camera looks down at
std::optional<std::uint32_t> g_tilt_preset_block; // where the curve's preset is written

// The camera has copied this frame's buttons from the pad (into s0, its button copy): a0 is 1 when it took them all.
// Otherwise a menu or a scene has the pad (the camera keeps only L, or nothing), and the stick leaves the camera alone
// too. The right stick presses the d-pad as well (bowgun aiming reads it), but the camera takes only the d-pad's own
// presses: a quick push would step its tilt level.
// Mouse aiming (--mouse-camera, while aiming a bowgun or a bow). Aiming does not move the camera: the d-pad turns the
// hunter's aim (the camera follows it) by 576 a frame and raises or lowers it by 5 a frame, from -100 to 100 (measured
// 2026-11-11, EU). While the hunter aims, the camera does not take the whole pad (a0 is 0 in the camera's hook) and
// the hunter's aim state is 5 (as it starts) or 10; then the mouse turns and raises the aim itself, a frame's
// motion of kMousePixelsPerPush counting as a frame of the d-pad.
constexpr std::uint32_t kGameSysPlayerSlot = 0x28;      // u8 in GameSys: the player slot this machine plays
constexpr std::uint32_t kPlayerManagerPlayers = 0x0C;   // Player*[6] in the PlayerManager, by player slot
constexpr std::uint32_t kPlayerAimYaw = 0x1F4;          // u16 in the Player: where the hunter faces and aims
constexpr std::uint32_t kPlayerAimYawCopy = 0x320;      // u16: its copy, kept equal while aiming
constexpr std::uint32_t kPlayerAimState = 0x11B0;       // u8: 5 as the aim starts, 10 while it holds
constexpr std::uint32_t kPlayerAimHeight = 0x67E;       // s8: the aim's height, -100 (down) to 100 (up)
constexpr float kAimTurnPerPush = 576.0f, kAimRaisePerPush = 5.0f;
constexpr int kAimHeightMost = 100;
float g_aim_turn_rest = 0.0f, g_aim_raise_rest = 0.0f;

// The Player of the hunter on this machine, 0 when there is none (horn_songs.cpp local_player).
std::uint32_t local_player(const psprecomp::GuestMemory &memory) {
    if constexpr (region::mh_game_sys.has_value() && region::mh_player_manager.has_value()) {
        const std::uint32_t sys = memory.load32(*region::mh_game_sys), manager = memory.load32(*region::mh_player_manager);
        if (!memory.contains(sys + kGameSysPlayerSlot) || !memory.contains(manager + kPlayerManagerPlayers, 24)) return 0;
        const std::uint32_t slot = memory.load8(sys + kGameSysPlayerSlot);
        if (slot >= 6) return 0;
        const std::uint32_t player = memory.load32(manager + kPlayerManagerPlayers + slot * 4);
        return memory.contains(player, kPlayerAimState + 1) ? player : 0;
    } else {
        (void)memory;
        return 0;
    }
}

void mouse_aim(Runtime &rt, float dx, float dy) {
    auto &memory = rt.memory();
    const std::uint32_t player = local_player(memory);
    const std::uint32_t state = player != 0 ? memory.load8(player + kPlayerAimState) : 0u;
    if (state != 5u && state != 10u) { // 5 as the aim starts, 10 while it holds
        g_aim_turn_rest = g_aim_raise_rest = 0.0f;
        return;
    }
    const float speed = g_mouse_speed.load() / kMousePixelsPerPush;
    // Left turns the aim up the angle, as the d-pad's Left; a turn and a raise too small for a whole step carry over.
    const float turn = std::clamp(-dx * speed, -kMouseMostPush, kMouseMostPush) * kAimTurnPerPush + g_aim_turn_rest;
    const long whole_turn = std::lround(turn);
    g_aim_turn_rest = turn - static_cast<float>(whole_turn);
    if (whole_turn != 0) {
        const auto yaw = static_cast<std::uint16_t>(memory.load16(player + kPlayerAimYaw) + static_cast<std::uint16_t>(whole_turn));
        memory.store16(player + kPlayerAimYaw, yaw);
        memory.store16(player + kPlayerAimYawCopy, yaw);
    }
    const float raise = std::clamp(-dy * speed, -kMouseMostPush, kMouseMostPush) * kAimRaisePerPush + g_aim_raise_rest;
    const long whole_raise = std::lround(raise);
    g_aim_raise_rest = raise - static_cast<float>(whole_raise);
    if (whole_raise != 0) {
        const int height = std::clamp(static_cast<int>(static_cast<std::int8_t>(memory.load8(player + kPlayerAimHeight))) +
                                          static_cast<int>(whole_raise), -kAimHeightMost, kAimHeightMost);
        memory.store8(player + kPlayerAimHeight, static_cast<std::uint8_t>(static_cast<std::int8_t>(height)));
    }
}

// --widescreen. The game's 3D camera keeps its aspect ratio (width over height) at camera + 8, which the projection reads
// for every picture. The two functions that set a camera up store the PSP's 480:272 there (built with lui/ori in v0);
// their call patches (the region map's mh_camera_aspect_made and mh_camera_aspect_reset) put the window's shape in v0
// instead. The main camera (EU 0x09998D30, JP 0x09994A70) is set up again whenever a screen or a zone loads; the game
// can set up others in between. Every camera set up is remembered, and at every host poll each one that still holds
// 480:272 or a shape put there before gets the wanted shape, so a change of window or setting applies at once, also to
// a camera the game reset itself. The camera's update builds its projection again only when camera + 12 differs from
// the copy it keeps at camera + 16 (the copy is taken as it builds it), so a shape written from outside also changes
// that copy: the next update builds the projection with the new shape. The GL backend stretches the picture to the
// same shape (gl_backend.cpp).
constexpr std::uint32_t kCameraAspect = 8;             // float
constexpr std::uint32_t kCameraBuilt = 12;             // float, read by the projection
constexpr std::uint32_t kCameraBuiltCopy = 16;         // float, kCameraBuilt as the projection was last built
constexpr std::uint32_t kPspAspectBits = 0x3FE1E1E2u;  // 480 / 272, as the game builds it
std::atomic<std::uint32_t> g_wanted_aspect{kPspAspectBits}; // from the frontend at every poll
std::vector<std::uint32_t> g_cameras;                   // the cameras set up so far (the latest last)
constexpr std::uint32_t kHunterContactRecord = 0x290u, kHunterGroundHeight = 0x2CCu;
#if defined(MHF_HAS_FRONTEND)
constexpr std::uint32_t kRenderCameraViewOffset = 2944;
constexpr std::uint32_t kRenderPlayerAreaOffset = 0x29Au;
mhf::psp::Frontend *g_render_camera_frontend{};
mhf::psp::RenderCameraInput g_render_camera_inputs{};
mhf::psp::RenderActorRoot g_render_actor_root{};

constexpr std::uint32_t kHunterNodeSize = 592u, kHunterSkinMatrix = 80u;
constexpr std::uint32_t kHunterBindMatrix = 16u, kHunterWorldMatrix = 144u;

struct HunterRenderPose;
std::shared_ptr<HunterRenderPose> g_hunter_pose;
std::shared_ptr<const HunterRenderPose> g_previous_hunter_pose;
std::shared_ptr<HunterRenderPose> capture_render_actor_pose(
    const psprecomp::GuestMemory &memory, const Context &ctx, const mhf::psp::RenderActorRoot &root);

void publish_render_actor_root(Runtime &rt, Context &ctx) {
    if (!region::mh_render_actor_root_caller || ctx.gpr[31] != *region::mh_render_actor_root_caller ||
        !g_render_camera_frontend) return;
    const auto &memory = rt.memory();
    const auto player = local_player(memory);
    const auto model = ctx.gpr[4];
    const auto parent = ctx.gpr[5];
    constexpr std::uint32_t kPositionOffset = 0x200u;
    if (!player || model < player + 0x1000u || model >= player + 0x4300u ||
        !memory.contains(parent, 64u) || !memory.contains(player + kRenderPlayerAreaOffset, 2u)) return;

    mhf::psp::RenderActorRoot root{};
    root.area = memory.load16(player + kRenderPlayerAreaOffset);
    if (!root.area || (g_monster_tracker.in_active_quest() && root.area != g_monster_tracker.player_area())) return;
    for (unsigned axis = 0; axis < root.position.size(); ++axis) {
        const auto word = memory.load32(parent + (12u + axis) * 4u);
        if (word != memory.load32(player + kPositionOffset + axis * 4u)) return;
        root.position[axis] = std::bit_cast<float>(word);
        if (!std::isfinite(root.position[axis])) return;
    }
    root.flip = mhf::psp::display_state(rt).frames + 1u;
    root.actor = (static_cast<std::uint64_t>(player) << 32u) | model;
    if (memory.contains(player, 4u)) {
        const auto vtable = memory.load32(player);
        if (vtable && memory.contains(vtable, 16u))
            root.draw_tag = world_draw_tag(player, memory.load32(vtable + 12u));
    }
    if constexpr (kFucomplete) {
        static const bool trace = [] {
            const char *value = std::getenv("MHF_TRACE_NATIVE_ROOT_CONTACT");
            return value && value[0] == '1';
        }();
        // These are the hunter collision query outputs also used by the water-contact trace.
        if (memory.contains(player + kHunterGroundHeight, 4u)) {
            const auto contact = memory.load32(player + kHunterContactRecord);
            const auto ground = std::bit_cast<float>(memory.load32(player + kHunterGroundHeight));
            root.on_collision_ground = contact != 0u && root.position[1] == ground;
            if (trace) {
                std::fprintf(stderr, "[mhfu][native-root-contact] flip=%llu area=%u x=%.3f y=%.3f z=%.3f ground=%.3f contact=%08x\n",
                             static_cast<unsigned long long>(root.flip), static_cast<unsigned>(root.area),
                             static_cast<double>(root.position[0]), static_cast<double>(root.position[1]),
                             static_cast<double>(root.position[2]), static_cast<double>(ground), contact);
            }
        }
    }
    g_hunter_pose = capture_render_actor_pose(memory, ctx, root);
    g_render_actor_root = root;
    g_render_camera_frontend->set_render_actor_root(root);
}

struct RenderNodeChannel {
    std::array<mhf::mhfu::NativeAnimationKey, 12> keys;
    std::uint64_t flip{};
    std::uint32_t source{}, clip{};
    float previous_time{}, time{}, scale{};
    unsigned count{};
    bool wrapped{};
};

struct RenderNodeAnimation {
    std::uint32_t node{};
    std::uint64_t flip{};
    std::array<RenderNodeChannel, 6> channels;
};

std::array<RenderNodeAnimation, 64> g_render_node_animation{};

using mhf::mhfu::NativeMatrix;

std::array<NativeMatrix, 64> g_hunter_world_endpoints;

NativeMatrix read_native_matrix(const psprecomp::GuestMemory &memory, std::uint32_t address) {
    NativeMatrix matrix;
    for (unsigned i = 0; i < matrix.size(); ++i)
        matrix[i] = std::bit_cast<float>(memory.load32(address + i * 4u));
    return matrix;
}

// The model mesh writer saves the caller's player model container. Its wrapper
// saves the current equipment slot before dispatching individual palette groups.
std::optional<unsigned> render_equipment_slot(const psprecomp::GuestMemory &memory, const Context &ctx,
                                              std::uint32_t model, std::uint32_t hierarchy) {
    if (!region::mh_render_equipment_mesh_return || !region::mh_render_equipment_draw_return ||
        !memory.contains(ctx.gpr[29], 352u)) return std::nullopt;
    const auto stack = ctx.gpr[29];
    if (memory.load32(stack + 44u) != *region::mh_render_equipment_mesh_return ||
        memory.load32(stack + 348u) != *region::mh_render_equipment_draw_return) return std::nullopt;
    const auto slot = memory.load32(stack + 344u);
    const auto container = memory.load32(stack + 24u);
    if (!container || slot == 0u || slot > 5u ||
        !memory.contains(container, 2256u + slot * 320u) ||
        memory.load32(container + 400u) != hierarchy ||
        memory.load32(container + 2256u + (slot - 1u) * 320u + 272u) != model) return std::nullopt;
    return slot;
}

bool near_native_attachment(const NativeMatrix &a, const NativeMatrix &b) {
    for (unsigned i = 0; i < a.size(); ++i) {
        const float tolerance = i >= 12u && i < 15u ? 0.02f : 0.0002f;
        if (!(std::abs(a[i] - b[i]) <= tolerance)) return false;
    }
    return true;
}

std::optional<NativeMatrix> sample_render_node_local(const psprecomp::GuestMemory &memory, std::uint32_t local,
                                                     std::uint64_t flip, float phase,
                                                     unsigned &bound, unsigned &mismatches) {
    const auto entry = std::ranges::find(g_render_node_animation, local, &RenderNodeAnimation::node);
    if (entry == g_render_node_animation.end() || entry->flip != flip || !memory.contains(local, 100u))
        return std::nullopt;
    std::array<float, 6> channels{};
    for (unsigned lane = 0; lane < channels.size(); ++lane) {
        channels[lane] = std::bit_cast<float>(memory.load32(local + 76u + lane * 4u));
        if (!std::isfinite(channels[lane])) return std::nullopt;
    }
    bool changed = false;
    for (unsigned lane = 0; lane < channels.size(); ++lane) {
        const auto &track = entry->channels[lane];
        if (track.flip != flip || track.count == 0u) continue;
        const auto keys = std::span(track.keys).first(track.count);
        const auto endpoint = mhf::mhfu::evaluate_native_keys(keys, track.time);
        const auto sample = mhf::mhfu::evaluate_native_keys(keys, std::lerp(track.previous_time, track.time, phase));
        ++bound;
        if (!endpoint || !sample ||
            std::abs(*endpoint * track.scale - channels[lane]) > 1e-4f + std::abs(channels[lane]) * 2e-6f) {
            ++mismatches;
            continue;
        }
        const float value = *sample * track.scale;
        changed |= value != channels[lane];
        channels[lane] = value;
    }
    if (!changed) return std::nullopt;
    return mhf::mhfu::compose_native_local_matrix(channels);
}

struct HunterRenderPose final : mhf::psp::RenderActorPose {
    struct Channel {
        unsigned lane{}, first_key{}, key_count{};
        float previous_time{}, time{}, scale{};
    };
    struct Node {
        std::uint32_t address{};
        unsigned parent{}, first_channel{}, channel_count{};
        NativeMatrix local{};
        std::array<float, 3> parent_scale{}, scale{};
        std::array<float, 6> values{};
    };
    struct PaletteNode {
        enum class Transform { Joint, EquipmentOrientation, Fixed, Attachment };
        std::uint32_t address;
        unsigned driver;
        Transform transform = Transform::Joint;
        NativeMatrix bind{}, base{}, local{};
        bool continuous;

        NativeMatrix skin(const NativeMatrix &joint, bool endpoint) const {
            if (transform == Transform::Fixed) return mhf::mhfu::multiply_native_matrices(base, bind);
            if (transform == Transform::Joint) return mhf::mhfu::multiply_native_matrices(joint, bind);
            if (transform == Transform::Attachment) {
                const auto attached = endpoint ? base : mhf::mhfu::multiply_native_matrices(joint, local);
                return mhf::mhfu::multiply_native_matrices(attached, bind);
            }
            auto oriented = base;
            for (unsigned col = 0; col < 3u; ++col) {
                for (unsigned row = 0; row < 3u; ++row) {
                    float value = 0.0f;
                    for (unsigned axis = 0; axis < 3u; ++axis)
                        value += joint[axis * 4u + row] * local[col * 4u + axis];
                    oriented[col * 4u + row] = value;
                }
            }
            return mhf::mhfu::multiply_native_matrices(oriented, bind);
        }
    };
    struct LocalMotion {
        unsigned node{};
        NativeMatrix previous{};
        mhf::psp::interpolation::RigidMotion rotation{};
    };
    static constexpr unsigned kMaxNodes = 64u, kRootParent = kMaxNodes;

    NativeMatrix parent{};
    std::vector<Node> nodes;
    std::vector<Channel> channels;
    std::vector<mhf::mhfu::NativeAnimationKey> keys;
    std::vector<PaletteNode> palette;
    std::vector<LocalMotion> local_motions;
    std::uint64_t flip{}, actor{};
    std::uint32_t model{};
    bool world_endpoints_ready = false;
    bool stable_locals = false;
    const char *keyless_blocker = "source";
    unsigned wrapped_channels = 0;
    float wrap_from = 0.0f, wrap_to = 0.0f;

    std::optional<std::uint8_t> bind_palette_node(const psprecomp::GuestMemory &memory,
                                                 std::uint32_t address, bool primary, std::optional<unsigned> slot,
                                                 std::optional<std::uint32_t> attachment_joint,
                                                 const std::array<std::uint32_t, 12> &words) {
        const auto existing = std::ranges::find(palette, address, &PaletteNode::address);
        if (existing != palette.end()) return static_cast<std::uint8_t>(existing - palette.begin());
        if (palette.size() == 256u || !memory.contains(address, kHunterBindMatrix + 64u)) return std::nullopt;
        PaletteNode recipe{};
        recipe.address = address;
        recipe.bind = read_native_matrix(memory, address + kHunterBindMatrix);
        if (primary) {
            const auto driver = std::ranges::find(nodes, address, &Node::address);
            if (driver == nodes.end()) return std::nullopt;
            recipe.driver = static_cast<unsigned>(driver - nodes.begin());
            recipe.continuous = true;
        } else {
            if (!world_endpoints_ready) {
                for (std::size_t i = 0; i < nodes.size(); ++i)
                    g_hunter_world_endpoints[i] = read_native_matrix(memory, nodes[i].address + kHunterWorldMatrix);
                world_endpoints_ready = true;
            }
            const auto matches = [&](const PaletteNode &candidate) {
                const auto skin = candidate.skin(g_hunter_world_endpoints[candidate.driver], true);
                for (unsigned col = 0; col < 4u; ++col)
                    for (unsigned row = 0; row < 3u; ++row)
                        if ((std::bit_cast<std::uint32_t>(skin[col * 4u + row]) >> 8u) != words[col * 3u + row])
                            return false;
                return true;
            };
            const auto equipment = slot ? equipment_palette_node(memory, *slot, recipe)
                                 : attachment_joint ? attachment_palette_node(memory, *attachment_joint, recipe)
                                                    : std::nullopt;
            if (attachment_joint && flip % 30u == 29u)
                std::fprintf(stderr, "[mhfu][native-attachment] source=%llu expression=%d upload=%d\n",
                             static_cast<unsigned long long>(flip), equipment.has_value(),
                             equipment && matches(*equipment));
            if (equipment && matches(*equipment)) {
                recipe = *equipment;
            } else {
                // Older or separate draw paths can still select the joint directly.
                std::optional<unsigned> unique;
                for (unsigned i = 0; i < nodes.size(); ++i) {
                    recipe.driver = i;
                    if (!matches(recipe)) continue;
                    if (unique) return std::nullopt;
                    unique = i;
                }
                if (!unique) return std::nullopt;
                recipe.driver = *unique;
            }
            if (g_previous_hunter_pose && g_previous_hunter_pose->flip + 1u == flip &&
                g_previous_hunter_pose->actor == actor) {
                const auto &previous = *g_previous_hunter_pose;
                const auto old = std::ranges::find(previous.palette, address, &PaletteNode::address);
                const bool attachment = recipe.transform == PaletteNode::Transform::Attachment;
                recipe.continuous = old != previous.palette.end() && old->bind == recipe.bind &&
                                    old->transform == recipe.transform &&
                                    (attachment ? near_native_attachment(old->local, recipe.local)
                                                : old->base == recipe.base && old->local == recipe.local) &&
                                    (recipe.transform == PaletteNode::Transform::Fixed ||
                                     previous.nodes[old->driver].address == nodes[recipe.driver].address);
            }
        }
        const auto id = static_cast<std::uint8_t>(palette.size());
        palette.push_back(recipe);
        return id;
    }

    std::optional<PaletteNode> attachment_palette_node(const psprecomp::GuestMemory &memory, std::uint32_t joint_address,
                                                      PaletteNode recipe) const {
        if (!memory.contains(recipe.address + kHunterWorldMatrix, 64u)) return std::nullopt;
        const auto anchor = read_native_matrix(memory, joint_address);
        std::optional<unsigned> driver;
        // The overlay overwrites the saved joint's translation with the weapon
        // offset in place. Its three basis columns still identify the source.
        for (unsigned i = 0; i < nodes.size(); ++i) {
            const auto &joint = g_hunter_world_endpoints[i];
            if (!std::equal(joint.begin(), joint.begin() + 12u, anchor.begin())) continue;
            if (driver) return std::nullopt;
            driver = i;
        }
        NativeMatrix inverse;
        if (!driver) return std::nullopt;
        const auto &joint = g_hunter_world_endpoints[*driver];
        if (!mhf::psp::interpolation::affine_inverse(joint, inverse)) return std::nullopt;
        recipe.driver = *driver;
        recipe.transform = PaletteNode::Transform::Attachment;
        recipe.base = read_native_matrix(memory, recipe.address + kHunterWorldMatrix);
        recipe.local = mhf::mhfu::multiply_native_matrices(inverse, recipe.base);
        if (!near_native_attachment(mhf::mhfu::multiply_native_matrices(joint, recipe.local), recipe.base))
            return std::nullopt;
        return recipe;
    }

    std::optional<PaletteNode> equipment_palette_node(const psprecomp::GuestMemory &memory, unsigned slot,
                                                     PaletteNode recipe) const {
        constexpr std::uint32_t kJointIndex = 278u, kLocalMatrix = 336u, kBindTranslation = 192u;
        if (!region::mh_render_equipment_joint_table ||
            !memory.contains(recipe.address, kLocalMatrix + 64u)) return std::nullopt;
        const auto table_entry = *region::mh_render_equipment_joint_table + slot * 4u;
        if (!memory.contains(table_entry, 4u)) return std::nullopt;
        const auto table = memory.load32(table_entry);
        const auto index = memory.load16(recipe.address + kJointIndex);
        if (!table || !memory.contains(table + index * 2u, 2u)) return std::nullopt;
        const int joint = std::bit_cast<std::int16_t>(memory.load16(table + index * 2u));
        using Transform = PaletteNode::Transform;
        if (joint <= 0) {
            recipe.transform = Transform::Fixed;
            recipe.base[0] = recipe.base[5] = recipe.base[10] = 1.0f;
            for (unsigned axis = 0; axis < 4u; ++axis)
                recipe.base[12u + axis] = std::bit_cast<float>(memory.load32(recipe.address + kBindTranslation + 4u * axis));
        } else if (joint >= 64 && (slot == 2u || slot == 3u || slot == 5u)) {
            recipe.transform = Transform::Fixed;
            recipe.base = read_native_matrix(memory, recipe.address + kLocalMatrix);
        } else {
            const auto driver = std::ranges::find(nodes, model + (joint & 63) * kHunterNodeSize, &Node::address);
            if (driver == nodes.end()) return std::nullopt;
            recipe.driver = static_cast<unsigned>(driver - nodes.begin());
            if (joint >= 64) {
                recipe.transform = Transform::EquipmentOrientation;
                recipe.base = read_native_matrix(memory, recipe.address + kHunterWorldMatrix);
                recipe.local = read_native_matrix(memory, recipe.address + kLocalMatrix);
                // The guest replaces only the basis and preserves this model's remaining entries.
                for (unsigned col = 0; col < 3u; ++col)
                    for (unsigned row = 0; row < 3u; ++row)
                        recipe.base[col * 4u + row] = 0.0f;
            }
        }
        return recipe;
    }

    void prepare_keyless_motion(const HunterRenderPose &previous) {
        if (previous.flip + 1u != flip || previous.actor != actor) return;
        keyless_blocker = "parent";
        if (!std::equal(previous.parent.begin(), previous.parent.begin() + 12u, parent.begin()) ||
            previous.parent[13] != parent[13] || previous.parent[15] != parent[15]) return;
        keyless_blocker = "hierarchy";
        if (!std::ranges::equal(previous.nodes, nodes, [](const auto &a, const auto &b) {
                return a.address == b.address && a.parent == b.parent &&
                       a.scale == b.scale && a.parent_scale == b.parent_scale;
            })) return;

        // Only bridge small rigid changes within a continuous hierarchy.
        // Root placement and large/discontinuous motion retain their existing handling.
        constexpr float kMaxLocalTurn = 0.35f;
        constexpr float kMaxLocalStep = 12.0f;
        for (unsigned i = 0; i < nodes.size(); ++i) {
            const auto &older = previous.nodes[i].local;
            const auto &current = nodes[i].local;
            if (older == current) continue;
            const float dx = current[12] - older[12];
            const float dy = current[13] - older[13];
            const float dz = current[14] - older[14];
            auto older_basis = older;
            auto current_basis = current;
            std::fill_n(older_basis.begin() + 12u, 3u, 0.0f);
            std::fill_n(current_basis.begin() + 12u, 3u, 0.0f);
            mhf::psp::interpolation::RigidMotion rotation;
            const bool short_step = dx * dx + dy * dy + dz * dz <= kMaxLocalStep * kMaxLocalStep;
            const bool rigid = short_step && mhf::psp::interpolation::rigid_between(older_basis, current_basis, rotation);
            if (!rigid || !(rotation.angle <= kMaxLocalTurn)) {
                keyless_blocker = !short_step ? "distance" : !rigid ? "non_rigid" : "angle";
                local_motions.clear();
                return;
            }
            local_motions.push_back({i, older, rotation});
        }
        stable_locals = local_motions.empty();
        keyless_blocker = "none";
    }

    [[nodiscard]] bool sample(float phase, std::span<const std::uint8_t> requested,
                              std::span<Bone> matrices) const override {
        if (requested.size() != matrices.size() || !std::isfinite(phase) || phase < 0.0f || phase > 1.0f)
            return false;
        static const bool trace = [] {
            const char *value = std::getenv("MHF_TRACE_NATIVE_POSE_FALLBACK");
            return value && value[0] == '1';
        }();
        const auto fallback = [&](const char *reason) {
            if (trace && phase < 1.0f) {
                std::fprintf(stderr, "[mhfu][native-pose-fallback] flip=%llu reason=%s channels=%zu wraps=%u from=%.3f to=%.3f keyless_blocker=%s\n",
                             static_cast<unsigned long long>(flip), reason, channels.size(), wrapped_channels,
                             static_cast<double>(wrap_from), static_cast<double>(wrap_to), keyless_blocker);
            }
            return false;
        };
        const bool keyless = phase < 1.0f && !local_motions.empty();
        if (phase < 1.0f && channels.empty() && !stable_locals && !keyless) return fallback("channels");
        auto motion = local_motions.begin();
        std::array<NativeMatrix, kMaxNodes> world;
        for (unsigned i = 0; i < nodes.size(); ++i) {
            const auto &node = nodes[i];
            auto local = node.local;
            if (phase < 1.0f && node.channel_count != 0u) {
                auto values = node.values;
                for (const auto &channel : std::span(channels).subspan(node.first_channel, node.channel_count)) {
                    const auto channel_keys = std::span(keys).subspan(channel.first_key, channel.key_count);
                    const auto value = mhf::mhfu::evaluate_native_keys(
                        channel_keys, std::lerp(channel.previous_time, channel.time, phase));
                    if (!value) return fallback("key");
                    values[channel.lane] = *value * channel.scale;
                }
                local = mhf::mhfu::compose_native_local_matrix(values);
            } else if (keyless && motion != local_motions.end() && motion->node == i) {
                local = mhf::psp::interpolation::follow_rigid(motion->previous, motion->rotation, phase);
                for (unsigned axis = 12u; axis < 15u; ++axis)
                    local[axis] = std::lerp(motion->previous[axis], node.local[axis], phase);
                ++motion;
            }
            const auto scaled = mhf::mhfu::scale_native_local(local, node.parent_scale, node.scale);
            if (!scaled) return fallback("scale");
            world[i] = mhf::mhfu::multiply_native_matrices(
                node.parent == kRootParent ? parent : world[node.parent], *scaled);
        }
        for (unsigned i = 0; i < requested.size(); ++i) {
            if (requested[i] >= palette.size()) return fallback("palette");
            const auto &node = palette[requested[i]];
            if (phase < 1.0f && !node.continuous) return fallback("attachment");
            const auto skin = node.skin(world[node.driver], phase == 1.0f);
            for (unsigned col = 0; col < 4u; ++col) {
                for (unsigned row = 0; row < 3u; ++row) {
                    const float value = skin[col * 4u + row];
                    if (!std::isfinite(value)) return fallback("matrix");
                    const auto bits = std::bit_cast<std::uint32_t>(value) & 0xFFFFFF00u;
                    matrices[i][col * 3u + row] = std::bit_cast<float>(bits);
                }
            }
        }
        if (trace && keyless) {
            std::fprintf(stderr, "[mhfu][native-pose-keyless] flip=%llu joints=%zu wraps=%u phase=%.5f\n",
                         static_cast<unsigned long long>(flip), local_motions.size(), wrapped_channels,
                         static_cast<double>(phase));
        }
        return true;
    }
};

std::shared_ptr<HunterRenderPose> capture_render_actor_pose(
    const psprecomp::GuestMemory &memory, const Context &ctx, const mhf::psp::RenderActorRoot &root) {
    static const bool enabled = [] {
        const char *value = std::getenv("MHF_NATIVE_CHANNEL_PARITY");
        return value && value[0] == '1';
    }();
    if (!enabled || !memory.contains(ctx.gpr[6], 64u)) return {};
    const auto player = static_cast<std::uint32_t>(root.actor >> 32u);
    const auto flip = root.flip - 1u;
    auto pose = std::make_shared<HunterRenderPose>();
    pose->model = static_cast<std::uint32_t>(root.actor);
    pose->flip = root.flip;
    pose->actor = root.actor;
    pose->parent = read_native_matrix(memory, ctx.gpr[6]);
    pose->nodes.reserve(32u);
    pose->channels.reserve(64u);
    pose->keys.reserve(192u);
    pose->palette.reserve(32u);
    constexpr unsigned kLocal = 336u, kScale = 400u, kSibling = 328u, kChild = 332u;

    const auto walk = [&](auto &self, std::uint32_t address, unsigned parent,
                          const std::array<float, 3> &parent_scale) -> bool {
        if (!address) return true;
        if (pose->nodes.size() == HunterRenderPose::kMaxNodes || address < player + 0x1000u ||
            address >= player + 0x4300u || !memory.contains(address, kHunterNodeSize) ||
            std::ranges::find(pose->nodes, address, &HunterRenderPose::Node::address) != pose->nodes.end()) return false;
        const auto local = address + kLocal;
        HunterRenderPose::Node node{};
        node.address = address;
        node.parent = parent;
        node.parent_scale = parent_scale;
        node.local = read_native_matrix(memory, local);
        std::array<float, 3> cumulative{};
        for (unsigned axis = 0; axis < node.scale.size(); ++axis) {
            node.scale[axis] = std::bit_cast<float>(memory.load32(address + kScale + axis * 4u));
            cumulative[axis] = node.scale[axis] * parent_scale[axis];
        }
        const auto entry = std::ranges::find(g_render_node_animation, local, &RenderNodeAnimation::node);
        if (entry != g_render_node_animation.end() && entry->flip == flip) {
            for (unsigned lane = 0; lane < node.values.size(); ++lane)
                node.values[lane] = std::bit_cast<float>(memory.load32(local + 76u + lane * 4u));
            const auto recomposed = mhf::mhfu::compose_native_local_matrix(node.values);
            const bool same = std::equal(recomposed.begin(), recomposed.end(), node.local.begin(),
                                         [](float a, float b) { return std::abs(a - b) <= 2e-5f; });
            if (same) {
                node.first_channel = static_cast<unsigned>(pose->channels.size());
                for (unsigned lane = 0; lane < node.values.size(); ++lane) {
                    const auto &track = entry->channels[lane];
                    if (track.flip != flip) continue;
                    if (track.wrapped) {
                        ++pose->wrapped_channels;
                        pose->wrap_from = track.previous_time;
                        pose->wrap_to = track.time;
                    }
                    if (!track.count || track.previous_time == track.time) continue;
                    const auto keys = std::span(track.keys).first(track.count);
                    const auto endpoint = mhf::mhfu::evaluate_native_keys(keys, track.time);
                    const float tolerance = 1e-4f + std::abs(node.values[lane]) * 2e-6f;
                    if (!endpoint || !(std::abs(*endpoint * track.scale - node.values[lane]) <= tolerance)) continue;
                    pose->channels.push_back({lane, static_cast<unsigned>(pose->keys.size()), track.count,
                                              track.previous_time, track.time, track.scale});
                    pose->keys.insert(pose->keys.end(), keys.begin(), keys.end());
                    ++node.channel_count;
                }
            }
        }
        const auto index = static_cast<unsigned>(pose->nodes.size());
        pose->nodes.push_back(node);
        return self(self, memory.load32(address + kChild), index, cumulative) &&
               self(self, memory.load32(address + kSibling), parent, parent_scale);
    };
    if (!walk(walk, pose->model, HunterRenderPose::kRootParent, {ctx.fpr[12], ctx.fpr[13], ctx.fpr[14]}))
        return {};
    if (pose->channels.empty() && g_previous_hunter_pose)
        pose->prepare_keyless_motion(*g_previous_hunter_pose);
    return pose;
}

void finish_render_actor_pose(std::uint64_t source, std::uint64_t draw_tag) {
    auto &root = g_render_actor_root;
    if (!g_hunter_pose || root.flip != source || !draw_tag || draw_tag != root.draw_tag) return;
    g_previous_hunter_pose = std::move(g_hunter_pose);
    root.pose = g_previous_hunter_pose;
    g_render_camera_frontend->set_render_actor_root(root);
}

void tag_render_actor_palette(Runtime &rt, Context &ctx) {
    if (!region::mh_world_list_enqueue_caller) return;
    const auto &root = g_render_actor_root;
    const auto source = mhf::psp::display_state(rt).frames + 1u;
    const auto &memory = rt.memory();
    const auto command = ctx.gpr[18] & 0x0FFFFFFFu;
    if (root.flip != source || !root.actor ||
        !memory.contains(ctx.gpr[29] + 292u, 4u) || !memory.contains(ctx.gpr[20], 2u) ||
        !memory.contains(ctx.gpr[21], 2u) || !memory.contains(command, 13u * 4u)) return;
    const auto model = memory.load32(ctx.gpr[29] + 292u);
    auto &scope = g_world_draw_scope;
    const bool player_scope = scope.source == source && root.draw_tag &&
                              world_draw_tag(scope.object, scope.target) == root.draw_tag;
    const bool primary = model == static_cast<std::uint32_t>(root.actor);
    if (player_scope && ctx.gpr[19] == 0u) {
        if (primary) ++scope.hunter_palette_groups;
        else ++scope.other_palette_groups;
    }
    const auto slot = !primary && g_hunter_pose && player_scope
                        ? render_equipment_slot(memory, ctx, model, g_hunter_pose->model) : std::nullopt;
    WorldDrawScope::PaletteModel *trace_model = nullptr;
    std::optional<std::uint32_t> attachment_joint;
    if (!primary && player_scope && memory.contains(ctx.gpr[29] + 44u, 4u)) {
        const auto caller = memory.load32(ctx.gpr[29] + 44u);
        // The attachment renderer saves its selected hunter joint before applying
        // the attachment's local offset, then calls the mesh writer directly.
        if (!slot) {
            std::uint32_t joint = 0u;
            if (region::mh_render_weapon_mesh_return && caller == *region::mh_render_weapon_mesh_return)
                joint = ctx.gpr[29] + 320u + 208u;
            if (region::mh_render_village_attachment_mesh_return && caller == *region::mh_render_village_attachment_mesh_return)
                joint = ctx.gpr[29] + 320u + 176u;
            if (joint && memory.contains(joint, 64u)) attachment_joint = joint;
        }
        if (source % 30u == 29u) {
            for (auto &entry : scope.other_palette_models) {
                if (entry.uploads != 0u && (entry.model != model || entry.caller != caller)) continue;
                entry.model = model;
                entry.caller = caller;
                entry.slot = slot.value_or(0u);
                entry.groups += ctx.gpr[19] == 0u;
                ++entry.uploads;
                trace_model = &entry;
                break;
            }
        }
    }
    if (!primary && (!g_hunter_pose || !player_scope)) return;

    const auto node = memory.load8(ctx.gpr[20] + 1u);
    const auto address = model + node * kHunterNodeSize;
    const auto matrix = address + kHunterSkinMatrix;
    if (!memory.contains(matrix, 64u)) return;
    std::array<std::uint32_t, 12> words{};
    unsigned word = 0;
    for (unsigned col = 0; col < 4u; ++col) {
        for (unsigned row = 0; row < 3u; ++row) {
            words[word++] = memory.load32(matrix + col * 16u + row * 4u) >> 8u;
        }
    }
    const auto id = g_hunter_pose ? g_hunter_pose->bind_palette_node(memory, address, primary, slot, attachment_joint, words)
                                  : std::optional{node};
    if (!id) return;
    if (trace_model) ++trace_model->bound;
    mhf::psp::tag_gpu_bone_commands(rt, source, *region::mh_world_list_enqueue_caller, command, root.actor, root.draw_tag,
                                    memory.load8(ctx.gpr[20]), ctx.gpr[19], memory.load8(ctx.gpr[21] + 1u), *id, words);
}

float native_channel_word(const psprecomp::GuestMemory &memory, std::uint32_t address) {
    return static_cast<float>(std::bit_cast<std::int16_t>(memory.load16(address)));
}

mhf::mhfu::NativeAnimationKey read_native_animation_key(const psprecomp::GuestMemory &memory,
                                                         std::uint32_t address) {
    return {native_channel_word(memory, address + 2u), native_channel_word(memory, address),
            native_channel_word(memory, address + 4u), native_channel_word(memory, address + 6u)};
}

void retain_render_node_channel(const psprecomp::GuestMemory &memory, const Context &ctx, std::uint64_t flip,
                                std::uint32_t key_count) {
    if (!region::mh_render_actor_channel_return || ctx.gpr[31] != *region::mh_render_actor_channel_return) return;
    const auto node = ctx.gpr[4];
    constexpr unsigned kFirstChannel = 64u + 12u;
    const auto lane_offset = ctx.gpr[16] - (node + kFirstChannel);
    if (lane_offset >= 6u * 4u || lane_offset % 4u || !memory.contains(node + 100u, 4u)) return;
    const auto source = ctx.gpr[5];
    const auto clip = memory.load32(node + 100u);
    if (!clip) return;

    auto entry = std::ranges::find(g_render_node_animation, node, &RenderNodeAnimation::node);
    if (entry == g_render_node_animation.end()) {
        entry = std::ranges::find_if(g_render_node_animation, [flip](const auto &old) {
            return old.node == 0u || old.flip + 1u < flip;
        });
        if (entry == g_render_node_animation.end()) return;
        *entry = {};
        entry->node = node;
    }
    entry->flip = flip;
    auto &track = entry->channels[lane_offset / 4u];
    const float time = ctx.fpr[12];
    if (track.flip == flip && track.clip == clip && track.source == source && track.time == time) return;
    const bool same_channel = track.flip + 1u == flip && track.source == source && track.clip == clip;
    track.wrapped = same_channel && time < track.time;
    const bool continuous = same_channel && !track.wrapped && time - track.time <= 8.0f;
    track.previous_time = (continuous || track.wrapped) ? track.time : time;
    track.flip = flip;
    track.source = source;
    track.clip = clip;
    track.time = time;
    track.scale = (memory.load16(source) & 56u) ? std::bit_cast<float>(0x39C90FDBu) : 1.0f / 16.0f;
    track.count = 0;
    if (!continuous) return;

    const auto key_time = [&](unsigned index) {
        return native_channel_word(memory, source + 14u + index * 8u);
    };
    unsigned low = 0, high = key_count;
    while (low < high) {
        const unsigned mid = low + (high - low) / 2u;
        if (key_time(mid) < track.previous_time) low = mid + 1u;
        else high = mid;
    }
    const unsigned first = low == 0u ? 0u : low - 1u;
    for (unsigned i = first; i < key_count; ++i) {
        const auto key = read_native_animation_key(memory, source + 12u + i * 8u);
        if (track.count == track.keys.size() ||
            (track.count && key.time <= track.keys[track.count - 1u].time)) {
            track.count = 0;
            break;
        }
        track.keys[track.count++] = key;
        if (key.time >= time) break;
    }
}

bool check_render_actor_channel(Runtime &rt, Context &ctx) {
    if (!region::mh_render_actor_channel) return false;
    struct Probe {
        std::vector<mhf::mhfu::NativeAnimationKey> keys;
        std::uint64_t flip{};
        std::uint32_t scratch{};
        unsigned compared{}, mismatches{}, fractional{};
        float max_error{};
        bool sampling{};
    };
    static Probe probe;
    if (probe.sampling) return false;
    const auto flip = mhf::psp::display_state(rt).frames;
    auto &memory = rt.memory();
    const auto player = local_player(memory);
    const auto node = ctx.gpr[4];
    const auto channel = ctx.gpr[5];
    const auto cursor = ctx.gpr[6];
    const auto time = ctx.fpr[12];
    if (!player || node < player + 0x1200u || node >= player + 0x4300u ||
        !memory.contains(channel, 12u) || !memory.contains(cursor, 2u) ||
        !std::isfinite(time) || time < 0.0f) return false;
    const auto count = memory.load32(channel + 4u);
    if (!count || count > 2048u || !memory.contains(channel + 12u, count * 8u)) return false;
    retain_render_node_channel(memory, ctx, flip, count);
    if (flip % 30u != 0) return false;
    if (probe.flip != flip) {
        probe.flip = flip;
        probe.compared = probe.mismatches = probe.fractional = 0;
        probe.max_error = 0.0f;
    }
    constexpr unsigned kComparisons = 32u;
    if (probe.compared >= kComparisons) return false;
    auto &keys = probe.keys;
    keys.clear();
    keys.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto key = read_native_animation_key(memory, channel + 12u + i * 8u);
        if (!keys.empty() && key.time <= keys.back().time) return false;
        keys.push_back(key);
    }
    if (!probe.scratch) {
        probe.scratch = rt.allocate_kernel_block("native-channel-reference", 256u).value_or(0);
        if (!probe.scratch) return false;
    }
    const auto saved_cursor = memory.load16(cursor);
    probe.sampling = true;
    const std::array sample_times{time, std::max(0.0f, time - 0.5f)};
    for (const float at : sample_times) {
        const auto sampled = mhf::mhfu::evaluate_native_keys(keys, at);
        if (!sampled) continue;
        Context call = ctx;
        call.set_gpr(6, probe.scratch);
        call.set_gpr(29, probe.scratch + 256u);
        call.fpr[12] = at;
        memory.store16(probe.scratch, saved_cursor);
        rt.call(call, *region::mh_render_actor_channel);
        const float expected = call.fpr[0];
        const float error = std::fabs(*sampled - expected);
        const bool match = std::isfinite(error) && error <= 0.01f + std::fabs(expected) * 2e-6f;
        ++probe.compared;
        probe.mismatches += !match;
        probe.fractional += at > keys.front().time && at < keys.back().time && std::floor(at) != at;
        if (std::isfinite(error)) probe.max_error = std::max(probe.max_error, error);
    }
    probe.sampling = false;
    if (probe.compared >= kComparisons) {
        std::fprintf(stderr, "[native-channel] flip=%llu compared=%u fractional=%u mismatches=%u max_error=%.6f\n",
                     static_cast<unsigned long long>(flip), probe.compared, probe.fractional, probe.mismatches,
                     static_cast<double>(probe.max_error));
    }
    return false;
}

void check_render_actor_local(Runtime &rt, Context &ctx) {
    if (!g_monster_tracker.in_active_quest()) return;
    const auto flip = mhf::psp::display_state(rt).frames;
    if (flip % 30u != 0u) return;
    struct Probe {
        std::uint64_t flip{};
        unsigned matched{}, mismatches{};
        unsigned channels{}, channel_mismatches{}, sampled_nodes{};
        float max_error{};
    };
    static Probe probe;
    if (probe.flip != flip) {
        if (probe.matched || probe.mismatches)
            std::fprintf(stderr, "[native-local] flip=%llu matched=%u mismatches=%u max_error=%.7f "
                                 "bound_channels=%u channel_mismatches=%u sampled_nodes=%u\n",
                         static_cast<unsigned long long>(probe.flip), probe.matched, probe.mismatches,
                         static_cast<double>(probe.max_error), probe.channels, probe.channel_mismatches,
                         probe.sampled_nodes);
        probe = {.flip = flip};
    }
    const auto &memory = rt.memory();
    const auto player = local_player(memory);
    const auto node = ctx.gpr[16];
    if (!player || node < player + 0x1200u || node >= player + 0x4300u || !memory.contains(node, 100u)) return;

    constexpr unsigned kRotationChannels = 64u + 12u;
    std::array<float, 6> channels{};
    for (unsigned axis = 0; axis < channels.size(); ++axis) {
        channels[axis] = std::bit_cast<float>(memory.load32(node + kRotationChannels + axis * 4u));
        if (!std::isfinite(channels[axis])) return;
    }
    const auto local = mhf::mhfu::compose_native_local_matrix(channels);
    bool same = true;
    for (unsigned i = 0; i < local.size(); ++i) {
        const float reference = std::bit_cast<float>(memory.load32(node + i * 4u));
        const float error = std::abs(reference - local[i]);
        same &= error <= 2e-5f;
        if (std::isfinite(error)) probe.max_error = std::max(probe.max_error, error);
    }
    if (same) ++probe.matched;
    else ++probe.mismatches;
    const auto sampled = sample_render_node_local(memory, node, flip, 0.5f, probe.channels, probe.channel_mismatches);
    if (sampled && *sampled != local) ++probe.sampled_nodes;
}

void capture_render_camera_inputs(Runtime &rt, Context &ctx) {
    if (!region::mh_render_camera_ptr) return;
    const auto &memory = rt.memory();
    const auto camera = memory.load32(*region::mh_render_camera_ptr);
    if (!camera || ctx.gpr[4] != camera + kRenderCameraViewOffset) return;
    auto &inputs = g_render_camera_inputs;
    inputs = {};
    const std::array vectors{&inputs.eye, &inputs.target, &inputs.up};
    for (unsigned i = 0; i < vectors.size(); ++i) {
        const auto address = ctx.gpr[5u + i];
        if (!memory.contains(address, 3u * sizeof(float))) return;
        for (unsigned j = 0; j < vectors[i]->size(); ++j) {
            (*vectors[i])[j] = std::bit_cast<float>(memory.load32(address + j * 4u));
        }
    }
    inputs.camera = camera;
    inputs.flip = mhf::psp::display_state(rt).frames + 1u;
    inputs.has_look_at = true;
}

void publish_render_camera_inputs(Runtime &rt, Context &) {
    if (!region::mh_render_camera_ptr || !g_render_camera_frontend) return;
    auto inputs = g_render_camera_inputs;
    const auto &memory = rt.memory();
    constexpr std::uint32_t kProjectionOffset = 3072;
    constexpr std::uint32_t kInverseOffset = 3136;
    const auto camera = memory.load32(*region::mh_render_camera_ptr);
    const auto flip = mhf::psp::display_state(rt).frames + 1u;
    if (!camera ||
        !memory.contains(camera + kRenderCameraViewOffset, kInverseOffset + 64u - kRenderCameraViewOffset)) return;
    inputs.has_look_at = inputs.has_look_at && inputs.camera == camera && inputs.flip == flip;
    inputs.camera = camera;
    inputs.flip = flip;
    inputs.area = g_monster_tracker.player_area();
    if (!g_monster_tracker.in_active_quest()) {
        const auto player = local_player(memory);
        if (!player || !memory.contains(player + kRenderPlayerAreaOffset, 2u)) return;
        inputs.area = memory.load16(player + kRenderPlayerAreaOffset);
    }
    if (!inputs.area) return;
    static const bool trace_menu = [] {
        const auto *value = std::getenv("MHF_TRACE_NATIVE_WORLD_MENU");
        return value && value[0] == '1';
    }();
    if (trace_menu && region::mh_game_sys && region::mh_cockpit) {
        const bool open = mhf::mhfu::quest_menu_open(memory, memory.load32(*region::mh_game_sys),
                                                    memory.load32(*region::mh_cockpit));
        static std::uint16_t last_area = 0u;
        static bool last_open = false;
        if (inputs.area != last_area || open != last_open) {
            std::fprintf(stderr, "[mhfu][native-world-menu] flip=%llu area=%u open=%d\n",
                         static_cast<unsigned long long>(inputs.flip), static_cast<unsigned>(inputs.area), open);
            last_area = inputs.area;
            last_open = open;
        }
    }
    for (unsigned i = 0; i < inputs.view.size(); ++i) {
        inputs.view[i] = std::bit_cast<float>(memory.load32(inputs.camera + kRenderCameraViewOffset + i * 4u));
        inputs.projection[i] = std::bit_cast<float>(memory.load32(inputs.camera + kProjectionOffset + i * 4u));
    }
    if (!inputs.has_look_at) {
        // A world pass can reuse its view without calling the look-at builder.
        // Verify the live view against the game's inverse before publishing it.
        std::array<float, 16> inverse{};
        for (unsigned i = 0; i < inverse.size(); ++i)
            inverse[i] = std::bit_cast<float>(memory.load32(camera + kInverseOffset + i * 4u));
        for (unsigned col = 0; col < 4u; ++col) {
            for (unsigned row = 0; row < 4u; ++row) {
                float value = 0.0f;
                for (unsigned k = 0; k < 4u; ++k)
                    value += inputs.view[k * 4u + row] * inverse[col * 4u + k];
                if (!(std::fabs(value - (row == col ? 1.0f : 0.0f)) < 0.02f)) return;
            }
        }
    }
    g_render_camera_frontend->set_render_camera(inputs);
}
#endif
std::vector<std::uint32_t> g_aspects_put;               // the shapes put into them so far (wider than 480:272)

void set_camera_aspect(Context &ctx, std::uint32_t camera) {
    const std::uint32_t wanted = g_wanted_aspect.load();
    ctx.gpr[2] = wanted; // v0: what the next instruction stores at camera + 8
    std::erase(g_cameras, camera);
    g_cameras.push_back(camera);
    if (g_cameras.size() > 16) g_cameras.erase(g_cameras.begin()); // the oldest: long gone
    if (wanted != kPspAspectBits && std::find(g_aspects_put.begin(), g_aspects_put.end(), wanted) == g_aspects_put.end()) {
        if (g_aspects_put.empty()) {
            std::fprintf(stderr, "[mhfu] widescreen: the camera at %08X draws at %.3f:1\n", camera, std::bit_cast<float>(wanted));
        }
        g_aspects_put.push_back(wanted);
    }
}
void on_camera_aspect_made(Runtime &, Context &ctx) { set_camera_aspect(ctx, ctx.gpr[16]); }  // s0 is the camera
void on_camera_aspect_reset(Runtime &, Context &ctx) { set_camera_aspect(ctx, ctx.gpr[4]); }  // a0 is the camera

// The camera's culling planes (view space, through the eye, the game draws characters and props only inside them),
// made at every update (call patch mh_camera_aspect_culling, right after). The game makes the side planes from the
// field of view alone, a little wider than the PSP's picture, and the top and bottom ones from those divided by the
// aspect ratio: with a wider shape the sides stay where they were (what the picture shows past them, an NPC, a post,
// is left out) and the top and bottom close in. With a wider shape than 480:272 the planes are made again as the PSP
// has them, the sides then widened by as much as the picture: everything keeps the margin it has on the PSP.
constexpr std::uint32_t kCameraCullLeft = 3408, kCameraCullRight = 3424, kCameraCullTop = 3440, kCameraCullBottom = 3456;
struct MistGroundSample {
    std::array<float, 3> point{};
    std::uint16_t area = 0;
};

std::optional<MistGroundSample> g_mist_ground;

void trace_swamp_effect(Runtime &rt, const Context &ctx, unsigned effect) {
    static const bool profile = [] {
        const char *value = std::getenv("MHF_VK_PROFILE");
        return value != nullptr && value[0] == '1';
    }();
    if (!profile || !g_monster_tracker.in_active_quest() || g_monster_tracker.player_area() != 71u) return;
    auto &memory = rt.memory();
    const auto object = ctx.gpr[4];
    if (object == 0 || !memory.contains(object, 104u)) return;
    const auto flags = memory.load32(object + 40u);
    const auto state = memory.load32(object + 92u);
    const auto phase = memory.load32(object + 96u);
    const auto value = memory.load32(object + 100u);
    std::fprintf(stderr, "[mhfu][swamp-effect] ms=%llu type=%u instance=%08x flags=%08x "
                         "state=%08x phase=%08x value=%08x\n",
                 static_cast<unsigned long long>(rt.now_us() / 1000u), effect, object, flags, state, phase, value);
}

float g_swamp_whitening = 0.0f;
std::uint16_t g_swamp_whitening_area = 0u;
std::uint64_t g_swamp_whitening_sample_us = 0;

void on_swamp_effect13_update(Runtime &rt, Context &ctx) {
    trace_swamp_effect(rt, ctx, 13u);
    if (!g_monster_tracker.in_active_quest()) return;
    const auto area = g_monster_tracker.player_area();
    if (area == 0u) return;
    const auto effect = ctx.gpr[4];
    auto &memory = rt.memory();
    if (effect == 0 || !memory.contains(effect + 0x64u, 4)) return;
    const float ramp = std::bit_cast<float>(memory.load32(effect + 0x64u));
    if (!std::isfinite(ramp) || ramp < 0.0f || ramp > 0.45f) return;
    g_swamp_whitening = std::min(ramp / 0.4f, 1.0f);
    g_swamp_whitening_area = area;
    g_swamp_whitening_sample_us = rt.now_us();
}
void on_swamp_effect19_update(Runtime &rt, Context &ctx) { trace_swamp_effect(rt, ctx, 19u); }

std::uint32_t g_stage_effect_mode = 0u;
std::uint32_t g_stage_flash_word = 0u;
std::uint16_t g_stage_weather_area = 0u;
std::uint64_t g_stage_weather_sample_us = 0u;

void on_stage_fog_draw(Runtime &rt, Context &ctx) {
    if (!g_monster_tracker.in_active_quest()) return;
    const auto stage = ctx.gpr[4];
    auto &memory = rt.memory();
    if (stage == 0 || !memory.contains(stage, 0x454u)) return;
    const std::uint32_t flash_word = memory.load32(stage + 0x3a0);
    const std::uint32_t effect_mode = memory.load32(stage + 0x444);
    g_stage_effect_mode = effect_mode;
    g_stage_flash_word = flash_word;
    g_stage_weather_area = g_monster_tracker.player_area();
    g_stage_weather_sample_us = rt.now_us();

    static const bool profile = [] {
        const char *value = std::getenv("MHF_VK_PROFILE");
        return value != nullptr && value[0] == '1';
    }();
    if (!profile) return;
    const std::array state{stage, static_cast<std::uint32_t>(g_stage_weather_area),
                           memory.load32(stage + 0x448), memory.load32(stage + 0x44c),
                           memory.load32(stage + 0x450), flash_word, effect_mode};
    static std::array<std::uint32_t, 7> previous{};
    if (state == previous) return;
    previous = state;
    std::fprintf(stderr, "[mhfu][stage-fog] ms=%llu area=%u begin=%.2f end=%.2f "
                         "color=%08x flash=%u timer=%u effect_mode=%u\n",
                 static_cast<unsigned long long>(rt.now_us() / 1000u), state[1],
                 std::bit_cast<float>(state[2]), std::bit_cast<float>(state[3]), state[4],
                 state[5] & 0xffffu, state[5] >> 16u, state[6]);
}

// World-locked per-area 64x64 cached terrain heightfield probed progressively via HitManager::GetGroundHit().
// Once a cell (gx, gz) is probed, its ground height is locked for the duration of the area so mist conforms
// to real slopes/banks while NEVER rising or falling as the hunter walks uphill!
struct AreaHeightCache {
    static constexpr std::uint32_t kN = mhf::psp::GroundHeightField::kSize;
    static constexpr float kCellCm = 150.0f; // 64 * 150 = 9600 cm (96m x 96m)
    std::uint16_t area = 0u;
    float origin_x = 0.0f;
    float origin_z = 0.0f;
    float basin_y = 0.0f;
    std::uint32_t revision = 0u;
    bool initialized = false;
    std::array<float, kN * kN> heights{};
    std::array<std::uint8_t, kN * kN> state{}; // 0=unprobed, 1=valid, 2=invalid/void
    std::shared_ptr<const std::array<float, kN * kN>> published;

    void reset(std::uint16_t new_area, float cx, float cz, float base_y) {
        area = new_area;
        origin_x = std::floor((cx - 0.5f * kCellCm * static_cast<float>(kN)) / kCellCm) * kCellCm;
        origin_z = std::floor((cz - 0.5f * kCellCm * static_cast<float>(kN)) / kCellCm) * kCellCm;
        basin_y = base_y;
        heights.fill(mhf::psp::GroundHeightField::kInvalidHeight);
        state.fill(0u);
        ++revision;
        published = std::make_shared<const std::array<float, kN * kN>>(heights);
        initialized = true;
    }

    void clear() {
        area = 0u;
        initialized = false;
        published.reset();
    }
};
AreaHeightCache g_area_height_cache;

#if MHF_MHFU_FUC
void trace_water_contact(Runtime &rt, std::uint16_t area, const std::array<float, 3> &point, float ground) {
    static const bool enabled = [] {
        const char *value = std::getenv("MHF_TRACE_WATER_CONTACT");
        return value != nullptr && value[0] == '1';
    }();
    if (!enabled) return;

    // FUComplete ObjBase::pl_flag_ck at 0x08865C80 reads this word for low flags.
    constexpr std::uint32_t kActorFlags = 0x288u;
    constexpr std::uint32_t kInWater = 0x20u;
    const auto player = g_monster_tracker.player_address();
    auto &memory = rt.memory();
    if (player == 0u || !memory.contains(player + kActorFlags, 4u)) return;

    // game_task's hunter collision call to game_sub:09C39588 passes these output fields.
    constexpr std::uint32_t kSurfaceHeight = 0x2A0u;
    if (!memory.contains(player + kHunterGroundHeight, 4u)) return;

    const auto contact = memory.load32(player + kHunterContactRecord);
    const auto surface_y = std::bit_cast<float>(memory.load32(player + kSurfaceHeight));
    const auto ground_y = std::bit_cast<float>(memory.load32(player + kHunterGroundHeight));
    const auto flags = memory.load32(player + kActorFlags);
    const bool in_water = (flags & kInWater) != 0;
    static std::uint16_t previous_area = 0;
    static bool previous_in_water = false;
    static std::uint32_t previous_contact = 0;
    static std::uint64_t last_us = 0;
    const auto now = rt.now_us();
    if (area == previous_area && in_water == previous_in_water && contact == previous_contact &&
        now >= last_us && now - last_us < 500'000u) {
        return;
    }
    previous_area = area;
    previous_in_water = in_water;
    previous_contact = contact;
    last_us = now;
    std::fprintf(stderr, "[mhfu][water-contact] ms=%llu area=%u in_water=%u flags=%08x "
                         "pos=(%.1f,%.1f,%.1f) probe_ground=%.1f contact=%08x ground=%.1f surface=%.1f\n",
                 static_cast<unsigned long long>(now / 1000u), static_cast<unsigned>(area),
                 in_water ? 1u : 0u, flags, point[0], point[1], point[2], ground, contact, ground_y, surface_y);
}
#endif


void sample_mist_ground(Runtime &rt, const Context &ctx) {
    g_mist_ground.reset();
    const auto area = g_monster_tracker.player_area();
    if (!g_monster_tracker.in_active_quest() || area == 0) {
        g_area_height_cache.clear();
        return;
    }

    auto &memory = rt.memory();
    static const bool profile = [] {
        const char *value = std::getenv("MHF_VK_PROFILE");
        return value != nullptr && value[0] == '1';
    }();
#if MHF_MHFU_FUC
    if (!region::mh_hit_manager || !region::mh_ground_height_query ||
        !memory.contains(*region::mh_hit_manager, 4)) return;
    const auto *overlay = rt.active_overlay_at(*region::mh_ground_height_query);
    if (!overlay || std::string_view(overlay->name).find("game_sub") == std::string_view::npos) return;
    const auto manager = memory.load32(*region::mh_hit_manager);
    if (manager == 0 || !memory.contains(manager, 4)) return;
    auto point = g_monster_tracker.player_pos();
    if (!std::all_of(point.begin(), point.end(), [](float v) { return std::isfinite(v); })) return;

    static std::optional<std::uint32_t> scratch;
    if (!scratch) scratch = rt.allocate_kernel_block("mist-ground-query", 32);
    if (!scratch) return;
    const auto aligned = (*scratch + 15u) & ~15u;

    auto probe_ground = [&](float wx, float wy_start, float wz) -> float {
        memory.store32(aligned, std::bit_cast<std::uint32_t>(wx));
        memory.store32(aligned + 4, std::bit_cast<std::uint32_t>(wy_start));
        memory.store32(aligned + 8, std::bit_cast<std::uint32_t>(wz));
        memory.store32(aligned + 12, std::bit_cast<std::uint32_t>(1.0f));
        auto query = ctx;
        query.gpr[4] = manager;
        query.gpr[5] = aligned;
        rt.call(query, *region::mh_ground_height_query);
        return query.fpr[0];
    };

    const float ground = probe_ground(point[0], point[1] + 40.0f, point[2]);
    trace_water_contact(rt, area, point, ground);
    if (!std::isfinite(ground) || std::fabs(ground - point[1]) > 120.0f) return;
    if (profile) {
        static unsigned samples = 0;
        if (++samples % 60u == 0u) {
            std::fprintf(stderr, "[mhfu][mist-ground] area=%u feet=%.2f collision=%.2f\n", area, point[1], ground);
        }
    }
    point[1] = ground;
    g_mist_ground = MistGroundSample{point, area};

    // Progressive amortized 64x64 XZ heightfield probing (up to 20 uncached cells per 30 Hz frame).
    if (!g_area_height_cache.initialized || g_area_height_cache.area != area) {
        g_area_height_cache.reset(area, point[0], point[2], ground);
    }
    const int hx = static_cast<int>(std::floor((point[0] - g_area_height_cache.origin_x) / AreaHeightCache::kCellCm));
    const int hz = static_cast<int>(std::floor((point[2] - g_area_height_cache.origin_z) / AreaHeightCache::kCellCm));
    constexpr int kMaxProbesPerFrame = 20;
    constexpr int kProbeRadius = 18; // 18 * 1.5m = 27m radius around hunter
    const float probe_top_y = std::max(point[1], g_area_height_cache.basin_y) + 340.0f;
    int probed = 0;
    bool dirty = false;
    for (int r = 0; r <= kProbeRadius && probed < kMaxProbesPerFrame; ++r) {
        for (int dz = -r; dz <= r && probed < kMaxProbesPerFrame; ++dz) {
            for (int dx = -r; dx <= r && probed < kMaxProbesPerFrame; ++dx) {
                if (r > 0 && std::abs(dx) != r && std::abs(dz) != r) continue;
                const int gx = hx + dx;
                const int gz = hz + dz;
                if (gx < 0 || gx >= static_cast<int>(AreaHeightCache::kN) ||
                    gz < 0 || gz >= static_cast<int>(AreaHeightCache::kN)) {
                    continue;
                }
                const std::size_t idx = static_cast<std::size_t>(gz) * AreaHeightCache::kN + static_cast<std::size_t>(gx);
                if (g_area_height_cache.state[idx] != 0u) continue;
                const float wx = g_area_height_cache.origin_x + (static_cast<float>(gx) + 0.5f) * AreaHeightCache::kCellCm;
                const float wz = g_area_height_cache.origin_z + (static_cast<float>(gz) + 0.5f) * AreaHeightCache::kCellCm;
                const float h = probe_ground(wx, probe_top_y, wz);
                if (std::isfinite(h) && std::fabs(h - g_area_height_cache.basin_y) <= 550.0f) {
                    g_area_height_cache.heights[idx] = h;
                    g_area_height_cache.state[idx] = 1u;
                    dirty = true;
                } else {
                    g_area_height_cache.state[idx] = 2u;
                }
                ++probed;
            }
        }
    }
    if (dirty) {
        ++g_area_height_cache.revision;
        g_area_height_cache.published = std::make_shared<const std::array<float, AreaHeightCache::kN * AreaHeightCache::kN>>(
            g_area_height_cache.heights);
    }
#else
    (void)ctx;
#endif
}

// FUComplete keeps the area-space view and its inverse in the active camera, before
// camera-relative transforms are submitted to the GE.
void publish_fog_camera(Runtime &rt, mhf::psp::Frontend &frontend) {
    mhf::psp::SceneCamera pose{};
    constexpr std::uint32_t view_offset = 2944;
    constexpr std::uint32_t inverse_offset = 3136;
    auto &memory = rt.memory();
    if (!g_cameras.empty()) {
        const auto camera = g_cameras.back();
        if (memory.contains(camera + view_offset, inverse_offset + 64u - view_offset)) {
            std::array<float, 16> inverse{};
            for (std::size_t i = 0; i < pose.world_to_eye.size(); ++i) {
                const auto byte = static_cast<std::uint32_t>(i) * 4u;
                pose.world_to_eye[i] = std::bit_cast<float>(memory.load32(camera + view_offset + byte));
                inverse[i] = std::bit_cast<float>(memory.load32(camera + inverse_offset + byte));
            }
            pose.valid = true;
            for (std::size_t col = 0; col < 4; ++col) {
                for (std::size_t row = 0; row < 4; ++row) {
                    float value = 0.0f;
                    for (std::size_t k = 0; k < 4; ++k) {
                        value += pose.world_to_eye[4 * k + row] * inverse[4 * col + k];
                    }
                    pose.valid &= std::fabs(value - (row == col ? 1.0f : 0.0f)) < 0.02f;
                }
            }
        }
    }
    if (pose.valid && g_monster_tracker.in_active_quest() && g_monster_tracker.player_area() != 0u) {
        pose.hunter_feet = g_monster_tracker.player_pos();
        pose.ground_area = g_monster_tracker.player_area();
        const auto now = rt.now_us();
        if (g_swamp_whitening_area == pose.ground_area && g_swamp_whitening_sample_us != 0 &&
            now >= g_swamp_whitening_sample_us && now - g_swamp_whitening_sample_us < 250'000u) {
            pose.ground_mist_weather = g_swamp_whitening;
        } else {
            g_swamp_whitening_sample_us = 0;
            g_swamp_whitening_area = 0u;
        }
        if (g_stage_weather_area == pose.ground_area && g_stage_weather_sample_us != 0 &&
            now >= g_stage_weather_sample_us && now - g_stage_weather_sample_us < 500'000u) {
            pose.stage_effect_mode = g_stage_effect_mode;
            const std::uint32_t flash_val = g_stage_flash_word & 0xFFFFu;
            if (flash_val > 0u) {
                pose.weather_flash = std::clamp(static_cast<float>(flash_val) / 255.0f, 0.0f, 1.0f);
                // Active stage lightning flash -> storm rain active.
                pose.weather_kind = mhf::psp::WeatherKind::Rain;
                pose.weather_intensity = 0.85f;
            }
        }
        if (g_mist_ground && g_mist_ground->area == g_monster_tracker.player_area()) {
            const auto &sample = g_mist_ground->point;
            if (std::hypot(sample[0] - pose.hunter_feet[0], sample[2] - pose.hunter_feet[2]) <= 40.0f) {
                pose.hunter_feet[1] = sample[1];
            }
        }
        pose.has_hunter_feet = std::all_of(pose.hunter_feet.begin(), pose.hunter_feet.end(),
                                           [](float value) { return std::isfinite(value); });
        // Populate area-space wake actors: hunter (slot 0) + active large AND small monsters in the same area!
        if (pose.has_hunter_feet) {
            pose.wake_actors[pose.wake_actor_count++] = {
                pose.hunter_feet[0], pose.hunter_feet[1], pose.hunter_feet[2], 74.0f
            };
        }
        for (const auto &mon : g_monster_tracker.large_monsters()) {
            if (pose.wake_actor_count >= mhf::psp::SceneCamera::kMaxWakeActors) break;
            if (mon.area != pose.ground_area || mon.hp <= 0) continue;
            if (!std::all_of(mon.pos.begin(), mon.pos.end(), [](float v) { return std::isfinite(v); })) continue;
            const float rad = (mon.max_hp > 3500) ? 195.0f : 145.0f;
            pose.wake_actors[pose.wake_actor_count++] = {mon.pos[0], mon.pos[1], mon.pos[2], rad};
        }
        for (const auto &mon : g_monster_tracker.small_monsters()) {
            if (pose.wake_actor_count >= mhf::psp::SceneCamera::kMaxWakeActors) break;
            if (mon.area != pose.ground_area || mon.hp <= 0) continue;
            if (!std::all_of(mon.pos.begin(), mon.pos.end(), [](float v) { return std::isfinite(v); })) continue;
            const float rad = (mon.max_hp > 180) ? 95.0f : 65.0f;
            pose.wake_actors[pose.wake_actor_count++] = {mon.pos[0], mon.pos[1], mon.pos[2], rad};
        }
        // Detect hunter evade roll (X) and melee ground-slam attacks (Triangle / Circle) in active quests.
        {
            static std::uint32_t s_prev_btns = 0u;
            static std::uint64_t s_roll_until_us = 0u;
            static std::uint64_t s_attack_impact_us = 0u;
            static std::uint64_t s_last_attack_us = 0u;
            const std::uint32_t btns = mhf::psp::controller_state(rt).buttons;
            const std::uint32_t pressed = btns & ~s_prev_btns;
            s_prev_btns = btns;
            constexpr std::uint32_t kBtnCross = 0x4000u;
            constexpr std::uint32_t kBtnTriangle = 0x1000u;
            constexpr std::uint32_t kBtnCircle = 0x2000u;
            if ((pressed & kBtnCross) != 0u) {
                s_roll_until_us = now + 460'000u;
            }
            pose.hunter_rolling = (now < s_roll_until_us);
            if ((pressed & (kBtnTriangle | kBtnCircle)) != 0u && now >= s_last_attack_us + 520'000u) {
                s_attack_impact_us = now + 260'000u;
                s_last_attack_us = now;
            }
            if (s_attack_impact_us != 0u && now >= s_attack_impact_us && pose.has_hunter_feet) {
                s_attack_impact_us = 0u;
                float fx = 0.0f, fz = 1.0f;
                const std::uint32_t player = g_monster_tracker.player_address();
                if (player != 0u && rt.memory().contains(player + kPlayerAimYaw, 2u)) {
                    const float yaw = static_cast<float>(rt.memory().load16(player + kPlayerAimYaw)) *
                                      (6.2831853f / 65536.0f);
                    fx = std::sin(yaw);
                    fz = std::cos(yaw);
                }
                if (pose.snow_impact_count < mhf::psp::SceneCamera::kMaxSnowImpacts) {
                    pose.snow_impacts[pose.snow_impact_count++] = {
                        pose.hunter_feet[0] + fx * 85.0f,
                        pose.hunter_feet[2] + fz * 85.0f,
                        52.0f,
                        1.0f
                    };
                }
            }
            // Drain melee hit-impact craters & 120 Hz combat hit VFX bursts from on_enemy_damage_apply.
            std::lock_guard<std::mutex> lock(g_hit_flash_mutex);
            for (const auto &imp : g_pending_snow_impacts) {
                if (pose.snow_impact_count >= mhf::psp::SceneCamera::kMaxSnowImpacts) break;
                pose.snow_impacts[pose.snow_impact_count++] = imp;
            }
            g_pending_snow_impacts.clear();
            std::erase_if(g_pending_combat_hits, [now](const TimedCombatHit &th) {
                return now < th.birth_us || (now - th.birth_us) > 150'000u;
            });
            for (const auto &th : g_pending_combat_hits) {
                if (pose.combat_hit_count >= mhf::psp::SceneCamera::kMaxCombatHits) break;
                pose.combat_hits[pose.combat_hit_count++] = th.hit;
            }
        }
        if (g_area_height_cache.initialized && g_area_height_cache.area == pose.ground_area &&
            g_area_height_cache.published) {
            pose.heightfield.origin_x = g_area_height_cache.origin_x;
            pose.heightfield.origin_z = g_area_height_cache.origin_z;
            pose.heightfield.cell_size = AreaHeightCache::kCellCm;
            pose.heightfield.revision = g_area_height_cache.revision;
            pose.heightfield.area = g_area_height_cache.area;
            pose.heightfield.valid = true;
            pose.heightfield.heights = g_area_height_cache.published;
        }
    }
    frontend.set_scene_camera(pose);
}

void on_camera_aspect_culling(Runtime &rt, Context &ctx) {
    auto &memory = rt.memory();
    const std::uint32_t camera = ctx.gpr[16]; // s0
    if (!memory.contains(camera + kCameraAspect, 4) ||
        !memory.contains(camera + kCameraCullLeft, kCameraCullBottom + 16 - kCameraCullLeft)) {
        return;
    }
    const float aspect = std::bit_cast<float>(memory.load32(camera + kCameraAspect));
    const float psp = std::bit_cast<float>(kPspAspectBits);
    if (!(aspect > psp * 1.001f) || aspect > 16.0f) return;
    // The right plane's normal is (cos a, 0, sin a) for a side half-angle a (the view looks down -z): tan a = z / x.
    const float x = std::bit_cast<float>(memory.load32(camera + kCameraCullRight));
    const float z = std::bit_cast<float>(memory.load32(camera + kCameraCullRight + 8));
    if (!(x > 1e-4f) || !(z > 0.0f)) return;
    const float side = z / x * (aspect / psp); // tan of the side half-angle, widened with the picture
    const float up = z / x / psp;              // tan of the top half-angle, as on the PSP
    const auto put = [&](std::uint32_t plane, float nx, float ny, float nz) {
        memory.store32(camera + plane, std::bit_cast<std::uint32_t>(nx));
        memory.store32(camera + plane + 4, std::bit_cast<std::uint32_t>(ny));
        memory.store32(camera + plane + 8, std::bit_cast<std::uint32_t>(nz));
    };
    const float side_len = std::sqrt(1.0f + side * side), up_len = std::sqrt(1.0f + up * up);
    put(kCameraCullLeft, -1.0f / side_len, 0.0f, side / side_len);
    put(kCameraCullRight, 1.0f / side_len, 0.0f, side / side_len);
    put(kCameraCullTop, 0.0f, 1.0f / up_len, up / up_len);
    put(kCameraCullBottom, 0.0f, -1.0f / up_len, up / up_len);
}

// At every host poll: the shape the frontend wants, into every remembered camera that holds 480:272 or a shape put there
// before. A camera holding anything else is left alone (the game set it itself, or that memory is something else now).
void keep_camera_aspect(Runtime &rt, float aspect) {
    const std::uint32_t wanted = aspect > 0.0f ? std::bit_cast<std::uint32_t>(aspect) : kPspAspectBits;
    g_wanted_aspect = wanted;
    if (wanted != kPspAspectBits && std::find(g_aspects_put.begin(), g_aspects_put.end(), wanted) == g_aspects_put.end()) {
        g_aspects_put.push_back(wanted);
    }
    auto &memory = rt.memory();
    for (const std::uint32_t camera : g_cameras) {
        if (!memory.contains(camera + kCameraAspect, kCameraBuiltCopy - kCameraAspect + 4)) continue;
        const std::uint32_t now = memory.load32(camera + kCameraAspect);
        if (now == wanted) continue;
        if (now == kPspAspectBits || std::find(g_aspects_put.begin(), g_aspects_put.end(), now) != g_aspects_put.end()) {
            memory.store32(camera + kCameraAspect, wanted);
            memory.store32(camera + kCameraBuiltCopy, memory.load32(camera + kCameraBuilt) ^ 1u); // build it again
        }
    }
}

void on_camera_buttons_copied(Runtime &rt, Context &ctx) {
    g_camera_has_pad = g_analog_camera.load() && ctx.gpr[kRegA0] == 1u; // off: the stick is the d-pad, as on the PSP
    // The mouse's motion since the last frame. It is read every frame, so motion while a menu or a scene had the pad is
    // dropped rather than turning the camera all at once afterwards.
    const auto &pad = mhf::psp::controller_state(rt);
    const double dx = g_mouse_known ? pad.mouse_x - g_mouse_last_x : 0.0, dy = g_mouse_known ? pad.mouse_y - g_mouse_last_y : 0.0;
    g_mouse_known = true;
    g_mouse_last_x = pad.mouse_x;
    g_mouse_last_y = pad.mouse_y;
    const bool mouse = g_camera_has_pad && g_mouse_camera.load();
    g_mouse_dx = mouse ? static_cast<float>(dx) : 0.0f;
    g_mouse_dy = mouse ? static_cast<float>(dy) : 0.0f;
    if (!mouse) g_turn_rest = 0.0f;
    // The camera does not have the pad: the hunter may be aiming, and then the mouse moves the aim.
    if (g_analog_camera.load() && g_mouse_camera.load() && ctx.gpr[kRegA0] != 1u) mouse_aim(rt, static_cast<float>(dx), static_cast<float>(dy));
    if (!g_camera_has_pad) return;
    constexpr std::uint32_t kDpad =
        mhf::psp::buttons::kUp | mhf::psp::buttons::kDown | mhf::psp::buttons::kLeft | mhf::psp::buttons::kRight;
    const std::uint32_t from_stick = kDpad & ~mhf::psp::controller_state(rt).dpad_buttons;
    const std::uint32_t copy = ctx.gpr[kRegS0] + kCameraButtons;
    if (!rt.memory().contains(copy, 4)) return;
    rt.memory().store16(copy, static_cast<std::uint16_t>(rt.memory().load16(copy) & ~from_stick));         // held
    rt.memory().store16(copy + 2, static_cast<std::uint16_t>(rt.memory().load16(copy + 2) & ~from_stick)); // pressed
}

// Before the camera tests the turn buttons (its button copy is in a1 as well): the stick, or else the mouse, holds Left
// or Right down.
void on_camera_turn_buttons_test(Runtime &rt, Context &ctx) {
    const std::uint32_t cam_ctrl = ctx.gpr[kRegS4];
    if (rt.memory().contains(cam_ctrl + kCameraYaw, 2u)) {
        g_camera_yaw.store(rt.memory().load16(cam_ctrl + kCameraYaw), std::memory_order_relaxed);
        g_camera_yaw_valid.store(true, std::memory_order_relaxed);
    }
    float x = mhf::psp::controller_state(rt).right_stick_x;
    g_turn_push = g_camera_has_pad ? stick_push(x) * g_turn_speed : 0.0f;
    if (g_turn_push == 0.0f && g_mouse_dx != 0.0f) {
        x = g_mouse_dx;
        g_turn_push = std::min(std::abs(g_mouse_dx) / kMousePixelsPerPush * g_mouse_speed, kMouseMostPush);
    } else {
        g_turn_rest = 0.0f;
    }
    if (g_turn_push == 0.0f) return;
    const std::uint32_t buttons = ctx.gpr[kRegS4] + kCameraButtons;
    if (!rt.memory().contains(buttons, 2)) return;
    constexpr std::uint32_t kTurn = mhf::psp::buttons::kLeft | mhf::psp::buttons::kRight;
    const std::uint32_t held = (rt.memory().load16(buttons) & ~kTurn) |
                               (x < 0.0f ? mhf::psp::buttons::kLeft : mhf::psp::buttons::kRight);
    rt.memory().store16(buttons, static_cast<std::uint16_t>(held));
    ctx.gpr[kRegA1] = held;
}

// The game has chosen this frame's turn (v1, its sign set by the camera setting): the push scales it. A mouse turn too
// small for a whole step carries its rest to the next frame, so slow motion still turns.
void on_camera_turn_amount_chosen(Runtime &, Context &ctx) {
    if (g_turn_push == 0.0f) return;
    const auto amount = static_cast<float>(static_cast<std::int32_t>(ctx.gpr[kRegV1]));
    float turn = amount * g_turn_push;
    if (g_mouse_dx != 0.0f) {
        if ((g_turn_rest < 0.0f) != (turn < 0.0f)) g_turn_rest = 0.0f; // the other way: start afresh
        turn += g_turn_rest;
        g_turn_rest = turn - static_cast<float>(std::lround(turn));
    }
    ctx.gpr[kRegV1] = static_cast<std::uint32_t>(static_cast<std::int32_t>(std::lround(turn)));
    g_turn_push = 0.0f;
}

using TiltCurve = std::array<CameraView, kTiltCurveLevels.size()>;

// The view on the tilt curve at `pitch` (between the first and last views' pitches): on the segment between two of
// the views, the point the camera looks down from at exactly that angle; above the default view, moved out to its
// distance.
CameraView tilt_curve_view(const TiltCurve &curve, float pitch) {
    std::size_t segment = 0;
    while (segment + 2 < curve.size() && pitch < curve[segment + 1].pitch()) ++segment;
    const CameraView &a = curve[segment], &b = curve[segment + 1];
    // rise(s) / back(s) = tan(pitch), both linear in s.
    const float slope = std::tan(pitch);
    const float back_a = a.preset[kEyeBack], back_b = b.preset[kEyeBack];
    const float denominator = (b.rise() - a.rise()) - slope * (back_b - back_a);
    const float s = denominator != 0.0f ? std::clamp((slope * back_a - a.rise()) / denominator, 0.0f, 1.0f) : 0.0f;
    CameraView view;
    for (std::size_t i = 0; i < view.preset.size(); ++i) view.preset[i] = a.preset[i] + (b.preset[i] - a.preset[i]) * s;
    view.fov = a.fov + (b.fov - a.fov) * s;
    if (pitch > curve[1].pitch()) { // above the default view: its distance and field of view
        const CameraView &level2 = curve[1];
        const float scale = std::hypot(level2.rise(), level2.preset[kEyeBack]) /
                            std::hypot(view.rise(), view.preset[kEyeBack]);
        const float rise = view.rise() * scale;
        view.preset[kEyeBack] *= scale;
        view.preset[kEyeY] = view.preset[kTargetY] + rise;
        view.fov = level2.fov;
    }
    return view;
}

// The camera has picked its preset and field of view from the tilt level. The stick moves the camera along the tilt
// curve, and the level follows to the nearest one. The d-pad still steps the level, and the camera goes to that
// level's own view until the stick tilts again.
void on_camera_tilt_preset_chosen(Runtime &rt, Context &ctx) {
    if (!g_analog_camera.load()) { // off (the in-game menu): the game's own views; on again, the tilt starts afresh
        g_tilt_known = false;
        return;
    }
    auto &memory = rt.memory();
    const std::uint32_t camera = ctx.gpr[kRegS4];
    const std::uint32_t level_at = ctx.gpr[kRegS0] + kTiltLevel;
    if (!memory.contains(camera + kCameraFov, kCameraPreset + 4u - kCameraFov) || !memory.contains(level_at)) return;
    const std::uint32_t table = memory.load32(camera + kCameraPresetTable);
    const int level = memory.load8(level_at);
    // A camera with a fixed preset of its own is not tilted.
    if (level >= kTiltLevels || memory.load32(camera + kCameraPreset) != tilt_preset(table, level)) return;

    std::array<CameraView, kTiltLevels> levels;
    for (int l = 0; l < kTiltLevels; ++l) {
        const std::uint32_t at = tilt_preset(table, l);
        if (!memory.contains(at, kPresetSize)) return;
        for (std::size_t i = 0; i < levels[l].preset.size(); ++i)
            levels[l].preset[i] = std::bit_cast<float>(memory.load32(at + static_cast<std::uint32_t>(i) * 4u));
        levels[l].fov = l == 0 ? kFovLevel0 : kFovOther;
    }
    TiltCurve curve;
    for (std::size_t i = 0; i < curve.size(); ++i) {
        curve[i] = levels[kTiltCurveLevels[i]];
        // The curve needs each view to look down less than the one before (the game's do); otherwise leave the levels.
        if (curve[i].preset[kEyeBack] <= 0.0f || (i > 0 && curve[i].pitch() >= curve[i - 1].pitch())) return;
    }

    if (!g_tilt_known || level != g_tilt_level) { // the first frame, or the d-pad stepped
        g_tilt_known = true;
        g_tilt_level = level;
        g_stick_tilted = false;
        g_tilt_pitch = levels[level].pitch();
    }
    float y = mhf::psp::controller_state(rt).right_stick_y;
    float push = g_camera_has_pad ? stick_push(y) * g_tilt_speed : 0.0f;
    if (push == 0.0f && g_mouse_dy != 0.0f) { // the mouse, when the stick is not tilting: up looks up, as the stick
        y = g_mouse_dy;
        push = std::min(std::abs(g_mouse_dy) / kMousePixelsPerPush * g_mouse_speed, kMouseMostPush);
    }
    if (push > 0.0f) {
        // Up raises the level (the camera looks from lower down), as the d-pad does, unless the setting reverses it.
        bool reversed = false;
        if constexpr (region::mh_game_sys.has_value()) {
            const std::uint32_t setting = memory.load32(*region::mh_game_sys) + kGameSysCameraSetting;
            reversed = memory.contains(setting) && memory.load8(setting) != 0;
        }
        const float raise = (y < 0.0f) != reversed ? push : -push;
        g_tilt_pitch = std::clamp(g_tilt_pitch - raise * kTiltPerFrame, curve.back().pitch(), curve.front().pitch());
        g_stick_tilted = true;
        int nearest = 0;
        for (int l = 1; l < kTiltLevels; ++l) {
            if (std::abs(levels[l].pitch() - g_tilt_pitch) < std::abs(levels[nearest].pitch() - g_tilt_pitch)) nearest = l;
        }
        g_tilt_level = nearest;
        memory.store8(level_at, static_cast<std::uint8_t>(nearest));
    }
    if (!g_stick_tilted) return; // the game's own view of the level

    if (!g_tilt_preset_block) g_tilt_preset_block = rt.allocate_kernel_block("analog camera preset", kPresetSize);
    if (!g_tilt_preset_block) return;
    const float pitch = std::clamp(g_tilt_pitch, curve.back().pitch(), curve.front().pitch()); // areas differ
    const CameraView view = tilt_curve_view(curve, pitch);
    for (std::size_t i = 0; i < view.preset.size(); ++i) {
        memory.store32(*g_tilt_preset_block + static_cast<std::uint32_t>(i) * 4u,
                       std::bit_cast<std::uint32_t>(view.preset[i]));
    }
    memory.store32(camera + kCameraPreset, *g_tilt_preset_block);
    memory.store32(camera + kCameraFov, std::bit_cast<std::uint32_t>(view.fov)); // the game's wider one, if set, follows
}

// The disc's product code ("ULES01213") from its PARAM.SFO, which ad hoc servers use to group the players of one game.
std::string disc_product_code(const std::filesystem::path &disc_image) {
    try {
        mhf::psp::IsoImage image(disc_image);
        if (const auto entry = image.find("/PSP_GAME/PARAM.SFO")) {
            if (const auto sfo = mhf::psp::ParamSfo::parse(image.read_file(*entry, 0, entry->size))) return sfo->string("DISC_ID");
        }
    } catch (const std::exception &) {
    }
    return {};
}

// "AA:BB:CC:DD:EE:FF" (or with '-') as bytes. False for anything else.
bool parse_mac(const std::string &text, std::array<std::uint8_t, 6> &mac) {
    unsigned v[6];
    char sep[5];
    if (std::sscanf(text.c_str(), "%2x%c%2x%c%2x%c%2x%c%2x%c%2x", &v[0], &sep[0], &v[1], &sep[1], &v[2], &sep[2], &v[3], &sep[3], &v[4],
                    &sep[4], &v[5]) != 11) {
        return false;
    }
    for (const char c : sep) {
        if (c != ':' && c != '-') return false;
    }
    for (int i = 0; i < 6; ++i) mac[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v[i]);
    return true;
}

// "MHForever - <the disc's own title>": the window names the game that is running. The title comes from the disc image's
// PARAM.SFO (upper-case titles are shown in title case); without a readable image the window is just "MHForever".
std::string window_title(const std::filesystem::path &disc_image) {
    std::string title;
    try {
        if (!disc_image.empty()) {
            mhf::psp::IsoImage image(disc_image);
            if (const auto entry = image.find("/PSP_GAME/PARAM.SFO")) {
                if (const auto sfo = mhf::psp::ParamSfo::parse(image.read_file(*entry, 0, entry->size))) {
                    title = sfo->string("TITLE");
                }
            }
        }
    } catch (const std::exception &) {
    }
    // The disc's title carries a trademark sign (UTF-8 "\xE2\x84\xA2" or "\xC2\xAE"): not wanted in a window title.
    for (const char *mark : {"\xE2\x84\xA2", "\xC2\xAE"}) {
        for (std::size_t at = title.find(mark); at != std::string::npos; at = title.find(mark)) title.erase(at, std::strlen(mark));
    }
    while (!title.empty() && (title.back() == ' ' || title.back() == '\n')) title.pop_back();
    // A patched disc may end its title with its own version ("... COMPLETE v1.4.0"): dropped.
    if (const auto space = title.rfind(' '); space != std::string::npos && space + 2 < title.size() &&
        (title[space + 1] == 'v' || title[space + 1] == 'V') && title[space + 2] >= '0' && title[space + 2] <= '9') {
        title.erase(space);
    }
    // The taskbar cuts long window titles: a title longer than the retail "MONSTER HUNTER FREEDOM UNITE" (FUComplete's
    // "MONSTER HUNTER FREEDOM UNITE COMPLETE") drops its "MONSTER HUNTER " prefix, as the window already says MHForever.
    constexpr std::string_view kPrefix = "MONSTER HUNTER ";
    if (title.size() > 30 && title.size() > kPrefix.size()) {
        bool prefix = true;
        for (std::size_t i = 0; i < kPrefix.size(); ++i) {
            const char c = title[i] >= 'a' && title[i] <= 'z' ? static_cast<char>(title[i] - 'a' + 'A') : title[i];
            prefix = prefix && c == kPrefix[i];
        }
        if (prefix) title.erase(0, kPrefix.size());
    }
    if (title.empty()) return "MHForever";
    bool all_upper = true;
    for (const char c : title) all_upper = all_upper && !(c >= 'a' && c <= 'z');
    if (all_upper) {
        bool word_start = true;
        for (char &c : title) {
            const bool letter = c >= 'A' && c <= 'Z';
            if (letter && !word_start) c = static_cast<char>(c - 'A' + 'a');
            word_start = c == ' ' || c == '-';
        }
    }
    return "MHForever - " + title;
}

} // namespace

int main(int argc, char **argv) {
    mhf::psp::RuntimeOptions options;
    std::string exe;
    std::filesystem::path dump_folder;
    unsigned dump_every = 30;
    double dump_from = 0.0; // seconds of run time before frames are dumped
    double seconds = 0;
    bool window = false;
    bool auto_dialogs = false;
    bool software = false; // --software: draw with the CPU renderer even in a window
    std::string backend_name; // --backend vulkan|software (empty: Vulkan unless --software)
    int render_scale = 4;  // --scale N: internal resolution = N x 480x272 (GPU renderer)
    bool fullscreen = false;
    bool smooth_textures = false;
    int target_fps = 30; // --fps N: 0 = Uncapped/VRR, or 30..360 fps host presentation cap
    int frame_gen = -2;  // --frame-gen M: -1 = Auto (unlocked 3D interp), 0 = Off, 2..6 = x2..x6 (-2 = derive from --fps)
    int hud_size = 100; // --hud-size N: the quest HUD's size in percent (enhancement)
    bool widescreen = false; // --widescreen: the 3D fills a window wider than the PSP's screen (enhancement)
    // The projected shadows (enhancement): --projected-shadows turns them on, --no-whole-map-shadows leaves only the hunter and
    // monsters casting, --shadow-quality 0..2 (low by default), --shadow-darkness 0..100 (50: as each zone was tuned).
    bool projected_shadows = false, whole_map_shadows = true, enhanced_lighting = false;
    std::uint32_t vulkan_effects_mask = 0x3BFFFu;
    int fsr_mode = 0, fsr_quality = 2;
    int aa_mode = 1; // 0=Off, 1=FXAA, 2=MSAA 4x, 3=TAA
    int shadow_quality = 0, shadow_darkness = 50;
    bool true_weapon_values = false; // --true-weapon-values: menus show attack and element without display multipliers
    bool fast_supply_box = false; // --fast-supply-box: the supply box takes the next button soon after a take-out
    bool quest_autoclear = false; // --quest-autoclear: hold L + R + Select for 2 seconds during a quest to complete it
    bool smithy_browse = false; // --smithy-browse: the smithy's lists scroll with the R or Info panel open
    bool smithy_layout = false; // --smithy-layout: with Info open, Info on the left and the list with materials on the right
    bool analog_camera = false; // --analog-camera: the right stick turns and tilts the camera by how far it is pushed
    [[maybe_unused]] bool better_sharpness = false; // --better-sharpness: the quest HUD's segmented gauge
    bool horn_songs = false; // --horn-songs: the hunting horn's songs over the quest HUD (enhancement)
    std::string horn_songs_place = "next-to-sheet"; // --horn-songs-place: where (overlay/song_panel.hpp, parse_song_spot)
    bool guild_quest_scaling = false; // --guild-quest-scaling: dynamic 1P-4P scaling for Guild Hall/Event quests
    mhf::host::KeyBindings keyboard; // --keymap: the launcher's keyboard bindings
    mhf::host::PadBindings controller; // --padmap: the launcher's controller bindings
    std::string controls_file;         // --controls-file: where the in-game menu writes the bindings the player changes
    std::string texture_pack;          // --texture-pack: a texture pack's folder (MHF_TEXTURE_PACK too; the argument wins)
    bool pack_mipmaps = false;         // --pack-mipmaps: mip levels made for the pack's images that ship none
    int anisotropy = 16;               // --anisotropy N: the pack's anisotropic filtering, 1 (off) to 16
    std::string friends_file, friend_actions_file; // --friends-file, --friend-actions-file: friends in the Online tab
    std::string adhoc_nick;            // --adhoc-nick: the name other players see online (default: --name)
    std::vector<ScriptedPress> script;
    bool language_pick = false; // --language was given: the game screen that confirms it is answered by one press
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--iso" && i + 1 < argc) options.disc_image = argv[++i];
        else if (a == "--exe" && i + 1 < argc) exe = argv[++i];
        else if (a == "--memstick" && i + 1 < argc) options.memstick_root = argv[++i];
        else if (a == "--trace") options.trace_imports = true;
        else if (a == "--quiet-overlays") g_log_overlays = false;
        else if (a == "--dump-frames" && i + 1 < argc) dump_folder = argv[++i];
        else if (a == "--dump-every" && i + 1 < argc) dump_every = static_cast<unsigned>(std::stoul(argv[++i]));
        else if (a == "--dump-from" && i + 1 < argc) dump_from = std::stod(argv[++i]);
        else if (a == "--seconds" && i + 1 < argc) seconds = std::stod(argv[++i]);
        else if (a == "--window") window = true;
        else if (a == "--software") { software = true; backend_name = "software"; }
        else if (a == "--vulkan") { software = false; backend_name = "vulkan"; }
        else if (a == "--backend" && i + 1 < argc) {
            backend_name = argv[++i];
            software = (backend_name == "software" || backend_name == "sw");
        }
        else if (a == "--scale" && i + 1 < argc) render_scale = std::clamp(std::stoi(argv[++i]), 1, 10);
        else if (a == "--fullscreen") fullscreen = true;
        else if (a == "--smooth-textures") smooth_textures = true; // enhancement, off by default
        else if (a == "--fps" && i + 1 < argc) {
            const int v = std::stoi(argv[++i]);
            target_fps = (v <= 0) ? 0 : std::clamp(v, 30, 360);
        }
        else if (a == "--frame-gen" && i + 1 < argc) {
            const int v = std::stoi(argv[++i]);
            frame_gen = (v < 0) ? -1 : (v <= 1 ? 0 : std::clamp(v, 2, 6));
        }
        else if (a == "--hud-size" && i + 1 < argc) hud_size = std::clamp(std::stoi(argv[++i]), 50, 100); // enhancement
        else if (a == "--widescreen") widescreen = true; // enhancement, off by default
        else if (a == "--projected-shadows") projected_shadows = true; // enhancement, off by default
        else if (a == "--enhanced-lighting") enhanced_lighting = true;
        else if (a == "--no-enhanced-lighting") enhanced_lighting = false;
        else if (a == "--vulkan-effects-mask" && i + 1 < argc)
            vulkan_effects_mask = static_cast<std::uint32_t>(std::stoul(argv[++i], nullptr, 0)) & 0x3FFFFu;
        else if (a == "--fsr-mode" && i + 1 < argc)
            fsr_mode = std::clamp(std::stoi(argv[++i]), 0, 3);
        else if (a == "--fsr-quality" && i + 1 < argc)
            fsr_quality = std::clamp(std::stoi(argv[++i]), 0, 5);
        else if (a == "--aa-mode" && i + 1 < argc)
            aa_mode = std::clamp(std::stoi(argv[++i]), 0, 3);
        else if (a == "--no-whole-map-shadows") whole_map_shadows = false;
        else if (a == "--shadow-quality" && i + 1 < argc) shadow_quality = std::clamp(std::stoi(argv[++i]), 0, 2);
        else if (a == "--shadow-darkness" && i + 1 < argc) shadow_darkness = std::clamp(std::stoi(argv[++i]), 0, 100);
        else if (a == "--true-weapon-values") true_weapon_values = true; // enhancement, off by default
        else if (a == "--fast-supply-box") fast_supply_box = true; // enhancement, off by default
        else if (a == "--quest-autoclear") quest_autoclear = true; // enhancement, off by default
        else if (a == "--smithy-browse") smithy_browse = true; // enhancement, off by default
        else if (a == "--smithy-layout") smithy_layout = true; // enhancement, off by default; needs --smithy-browse
        else if (a == "--analog-camera") analog_camera = true; // enhancement, off by default
        else if (a == "--analog-camera-turn-speed" && i + 1 < argc)
            g_turn_speed = static_cast<float>(std::clamp(std::stoi(argv[++i]), 50, 200)) / 100.0f; // in percent
        else if (a == "--analog-camera-tilt-speed" && i + 1 < argc)
            g_tilt_speed = static_cast<float>(std::clamp(std::stoi(argv[++i]), 50, 200)) / 100.0f; // in percent
        else if (a == "--mouse-camera") g_mouse_camera = true; // enhancement, off by default; works with --analog-camera
        else if (a == "--mouse-camera-speed" && i + 1 < argc)
            g_mouse_speed = static_cast<float>(std::clamp(std::stoi(argv[++i]), 25, 300)) / 100.0f; // in percent
        else if (a == "--gathering-indicators") g_gathering.indicators = true;
        else if (a == "--auto-gathering-tools") g_gathering.automatic_tools = true;
        else if (a == "--infinite-gathering-tools") g_gathering.infinite_tools = true;
        else if (a == "--quest-box-icons") g_gathering.quest_box_icons = true;
        else if (a == "--modern-carving") g_gathering.modern_carving = true;
        else if (a == "--invulnerable-carve-quest") g_invulnerable_carve_quest = true; // enhancement, off by default
        else if (a == "--skip-quest-clear-timer") g_skip_quest_clear_timer = true;
        else if (a == "--item-pouch-loadouts") g_item_pouch_loadouts = true;
        else if (a == "--capturable-indicator") g_capturable_indicator = true;
        else if (a == "--quest-start-tracker") g_quest_start_tracker = true;
        else if (a == "--infinite-whetstone") g_infinite_whetstone = true;
        else if (a == "--damage-numbers") g_damage_numbers_enabled = true;
        else if (a == "--combo-books-from-box") g_combo_books_from_box = true;
        else if (a == "--infinite-paintballs") g_infinite_paintballs = true;
        else if (a == "--better-sharpness") better_sharpness = true;
        else if (a == "--key-quest-markers") g_key_quest_markers = true; // enhancement
        else if (a == "--horn-songs") horn_songs = true; // enhancement
        else if (a == "--horn-songs-place" && i + 1 < argc) horn_songs_place = argv[++i];
        else if (a == "--guild-quest-scaling") guild_quest_scaling = true; // enhancement, off by default
        else if (a == "--music-volume" && i + 1 < argc) options.music_volume = std::clamp(std::stoi(argv[++i]), 0, 100);
        else if (a == "--sfx-volume" && i + 1 < argc) options.sfx_volume = std::clamp(std::stoi(argv[++i]), 0, 100);
        else if (a == "--language" && i + 1 < argc) {
            // The PSP's system language, which the game reads with sceUtilityGetSystemParamInt(8). English by default.
            const std::string_view code = argv[++i];
            const auto found = std::find_if(std::begin(kLanguages), std::end(kLanguages),
                                            [code](const auto &entry) { return entry.first == code; });
            if (found == std::end(kLanguages)) {
                std::fprintf(stderr, "error: unknown --language '%.*s' (en, fr, de, es, it, jp)\n",
                             static_cast<int>(code.size()), code.data());
                return 2;
            }
            options.system_language = found->second;
            language_pick = true; // the screen that answers after the highlight is satisfied by the game itself
        }
        else if (a == "--keymap" && i + 1 < argc) keyboard = mhf::host::parse_keymap(argv[++i]);
        else if (a == "--padmap" && i + 1 < argc) controller = mhf::host::parse_padmap(argv[++i]);
        else if (a == "--controls-file" && i + 1 < argc) controls_file = argv[++i];
        else if (a == "--texture-pack" && i + 1 < argc) texture_pack = argv[++i];
        else if (a == "--pack-mipmaps") pack_mipmaps = true;
        else if (a == "--anisotropy" && i + 1 < argc) anisotropy = std::clamp(std::stoi(argv[++i]), 1, 16);
        else if (a == "--friends-file" && i + 1 < argc) friends_file = argv[++i];
        else if (a == "--friend-actions-file" && i + 1 < argc) friend_actions_file = argv[++i];
        else if (a == "--adhoc-server" && i + 1 < argc) options.adhoc_server = argv[++i]; // online play: an ad hoc server (PPSSPP's)
        else if (a == "--adhoc-nick" && i + 1 < argc) adhoc_nick = argv[++i];
        else if (a == "--adhoc-room" && i + 1 < argc) options.adhoc_room = argv[++i]; // a private room's code
        else if (a == "--adhoc-mac" && i + 1 < argc) {
            if (!parse_mac(argv[++i], options.adhoc_mac)) std::fprintf(stderr, "[mhfu] --adhoc-mac: not a MAC address, ignored\n");
        }
        else if (a == "--input" && i + 1 < argc) script = parse_input_script(argv[++i]);
        else if (a == "--name" && i + 1 < argc) options.osk_default_text = argv[++i]; // text typed into keyboards
        else if (a == "--font" && i + 1 < argc) options.custom_font = argv[++i]; // a font file of the player's
        else if (a == "--auto-dialogs") auto_dialogs = true; // system dialogs answer at once even in a window
        else {
            std::fprintf(stderr, "usage: %s --iso <image.iso> --exe <decrypted executable> [--trace] [--memstick <dir>]\n",
                         argv[0]);
            return 2;
        }
    }
    if (const char *baseline = std::getenv("MHF_PACE_BASELINE")) {
        const std::string_view profile = baseline;
        if (profile == "off" || profile == "auto" || profile == "75" || profile == "native-75") {
            target_fps = (profile == "75" || profile == "native-75") ? 75 : 0;
            frame_gen = (profile == "off" || profile == "native-75") ? 0 : -1;
            std::fprintf(stderr, "[mhfu][pace-baseline] target=%d frame_gen=%d\n", target_fps, frame_gen);
        }
    }
    if (options.disc_image.empty() || exe.empty()) {
        std::fprintf(stderr, "error: --iso and --exe are required\n");
        return 2;
    }
    if constexpr (!kTrueWeaponValuesMapped) {
        if (true_weapon_values) {
            std::fprintf(stderr, "[mhfu] --true-weapon-values: not mapped for this release, ignored\n");
            true_weapon_values = false;
        }
    }
    if constexpr (!kQuestAutoclearMapped) {
        if (quest_autoclear) {
            std::fprintf(stderr, "[mhfu] --quest-autoclear: not mapped for this release, ignored\n");
            quest_autoclear = false;
        }
    }
    // In a window the player answers the system dialogs (messages, keyboard, save/load) on screen.
    options.interactive_dialogs = window && !auto_dialogs;
    if (texture_pack.empty()) {
        if (const char *pack = std::getenv("MHF_TEXTURE_PACK")) texture_pack = pack;
    }
    if (options.adhoc_server.empty()) {
        if (const char *server = std::getenv("MHF_ADHOC_SERVER")) options.adhoc_server = server; // until the launcher sets it
    }
    const std::string product_code = disc_product_code(options.disc_image);
    options.adhoc_nickname = adhoc_nick.empty() ? options.osk_default_text : adhoc_nick;
    if (!options.adhoc_server.empty()) options.adhoc_product_code = product_code;
    // The halls' names start with these (docs/14-rooms-and-friends.md section 1): Freedom Unite's two modes, and the
    // Japanese release's "集会所" in Shift-JIS. Any other prefix the game uses is learnt when it joins a hall.
    options.adhoc_hall_prefixes = {"MHP2Q0", "MHP2A0", "\x8F\x57\x89\xEF\x8F\x8A"};
    try {
        Runtime runtime{options};
        runtime.load_elf(exe);
        read_display_multipliers(runtime);
        g_true_weapon_values = true_weapon_values;
        const auto programs = mhf::psp::generated::mhfu_programs();
        for (std::size_t i = 1; i < programs.size(); ++i) {
            runtime.add_overlay(*programs[i]);
        }
        runtime.register_hook("mh_overlay_prepare", &on_overlay_prepare);
        const bool key_quests_mapped = mhf::mhfu::key_quest_markers_mapped(programs);
        if (!key_quests_mapped && g_key_quest_markers) {
            std::fprintf(stderr, "[mhfu] --key-quest-markers: not mapped; re-run games/mhfu/tools/prepare.py\n");
            g_key_quest_markers = false;
        }
        if (key_quests_mapped && (window || g_key_quest_markers)) {
            runtime.register_hook("mh_quest_markers_begin", &on_quest_markers_begin);
            runtime.register_hook("mh_quest_markers_title", &on_quest_markers_title);
            runtime.register_hook("mh_quest_markers_end", &on_quest_markers_end);
        }
        // Hooks that read a switch every time, so the in-game menu can turn their enhancement on and off.
        g_fast_supply_box = fast_supply_box;
        g_quest_autoclear = quest_autoclear;
        runtime.register_hook("mh_supply_box_update", &on_supply_box_update);
        g_gathering.language = language_pick ? options.system_language
                               : kFucomplete ? 1 : product_code == "ULJM05500" ? 0 : options.system_language;
        bool gathering_icons_loaded = false;
        const auto load_gathering_icons = [&] {
            if (gathering_icons_loaded) return;
            gathering_icons_loaded = true; // failed loads keep the text fallback; do not retry every frame
            const char *gathering_icons = "unavailable (text fallback)";
            unsigned gathering_pack_atlases = 0;
            if (region::mh_gathering_hud_file && region::mh_gathering_items_file) {
                std::unique_ptr<mhf::psp::textures::Pack> pack;
                if (!texture_pack.empty()) {
                    const auto folder = mhf::psp::textures::Pack::locate(texture_pack, product_code);
                    std::string error;
                    if (!folder.empty()) pack = mhf::psp::textures::Pack::open(folder, product_code, error);
                }
                if (auto art = mhf::mhfu::load_game_gathering_art(options.disc_image, exe,
                        *region::mh_gathering_hud_file, *region::mh_gathering_items_file, pack.get(), &gathering_pack_atlases)) {
                    g_gathering.set_icons(std::move(*art));
                    gathering_icons = gathering_pack_atlases ? "selected texture pack" : "original game textures";
                }
                if (auto loadout_icons = mhf::mhfu::load_game_loadout_icons(options.disc_image, exe,
                        *region::mh_gathering_items_file, pack.get())) {
                    g_item_loadouts.set_icons(std::move(*loadout_icons));
                }
            }
            std::fprintf(stderr, "[gathering] icons: %s (%u/2 pack atlases, originals for the rest)\n",
                         gathering_icons, gathering_pack_atlases);
        };
        if (g_gathering.indicators || g_gathering.automatic_tools || g_gathering.infinite_tools ||
            g_gathering.quest_box_icons)
            load_gathering_icons();
        runtime.register_hook("mh_gathering_prompt_update", &on_gathering_update);
        g_guild_quest_scaling = guild_quest_scaling && kGuildScalingMapped;
        if constexpr (kGuildScalingMapped) {
            runtime.register_hook("mh_enemy_hp_begin", &on_enemy_hp_begin);
            runtime.register_hook("mh_enemy_hp_computed", &on_enemy_hp_computed);
            runtime.register_hook("mh_enemy_stagger_store", &on_enemy_stagger_store);
        } else if (guild_quest_scaling) {
            std::fprintf(stderr, "[mhfu] --guild-quest-scaling: not mapped for this release, ignored\n");
        }
        if constexpr (kFucomplete) {
            runtime.register_hook("mh_stage_fog_draw", &on_stage_fog_draw);
            if (window && !software) {
                runtime.register_hook("mh_world_draw_begin", &on_world_draw_begin);
                runtime.register_hook("mh_world_draw_end", &on_world_draw_end);
            }
            runtime.register_hook("mh_swamp_effect13_update", &on_swamp_effect13_update);
            runtime.register_hook("mh_swamp_effect19_update", &on_swamp_effect19_update);
            runtime.register_hook("mh_stage_flash_draw", &on_stage_fog_draw);
        }
        runtime.register_hook("mh_draw_wait", &on_draw_wait); // sleeps through the game's wait for its drawing
        if (smithy_layout) smithy_browse = true; // the layout scrolls the list with Info open
        if (smithy_browse && kSmithyBrowseMapped) {
            for (const char *patch : kSmithyBrowsePatches) runtime.enable_patch(patch);
            runtime.register_hook("mh_smithy_create_list_update", &on_smithy_create_list_update);
            runtime.register_hook("mh_smithy_improve_list_update", &on_smithy_improve_list_update);
            if (smithy_layout && kSmithyLayoutMapped) {
                for (const char *patch : kSmithyLayoutPatches) runtime.enable_patch(patch);
                runtime.register_hook("mh_smithy_panel_draw", &on_smithy_panel_draw);
                runtime.register_hook("mh_smithy_model_update", &on_smithy_model_update);
                g_smithy_layout = true;
            } else if (smithy_layout) {
                std::fprintf(stderr, "[mhfu] --smithy-layout: not mapped for this release, ignored\n");
            }
        } else if (smithy_browse) {
            std::fprintf(stderr, "[mhfu] --smithy-browse: not mapped for this release, ignored\n");
        }
        g_analog_camera = analog_camera;
        { // the region map's call patches (FUComplete's camera function runs in the interpreter, which runs them too)
            runtime.register_hook("mh_camera_aspect_made", &on_camera_aspect_made); // widescreen
            runtime.register_hook("mh_camera_aspect_reset", &on_camera_aspect_reset);
            runtime.register_hook("mh_camera_aspect_culling", &on_camera_aspect_culling);
            runtime.register_hook("mh_camera_buttons_copied", &on_camera_buttons_copied);
            runtime.register_hook("mh_camera_turn_buttons_test", &on_camera_turn_buttons_test);
            runtime.register_hook("mh_camera_turn_amount_chosen", &on_camera_turn_amount_chosen);
            runtime.register_hook("mh_camera_tilt_preset_chosen", &on_camera_tilt_preset_chosen);
        }
        if constexpr (kCarveInvulnMapped) {
            runtime.register_call_filter("mh_carve_invuln_damage", &filter_carve_invuln_damage);
            runtime.register_call_filter("mh_carve_invuln_roar_wind", &filter_carve_invuln_roar_wind);
        }
        runtime.register_hook("mh_combine_rate_done", &on_combine_rate_done);
        runtime.register_hook("mh_enemy_damage_apply", &on_enemy_damage_apply);
        runtime.register_hook("mh_item_box_update", &on_item_box_update);
        runtime.register_hook("mh_minimap_enemy_color", &on_minimap_enemy_color);
        if (!controls_file.empty()) {
            g_item_loadouts.set_storage_path((std::filesystem::path(controls_file).parent_path() / "item_loadouts.txt").string());
        } else if (!options.memstick_root.empty()) {
            g_item_loadouts.set_storage_path((std::filesystem::path(options.memstick_root) / "item_loadouts.txt").string());
        }
        if (auto text_arc = mhf::mhfu::load_game_text_archive(options.disc_image, exe); !text_arc.empty()) {
            g_item_loadouts.set_text_archive(std::move(text_arc));
        }
        std::function<void()> extra;
        if (!dump_folder.empty() || seconds > 0 || !script.empty() || language_pick) {
            if (!dump_folder.empty()) std::filesystem::create_directories(dump_folder);
            auto *rt = &runtime;
            std::uint64_t last_vblank = 0;
            unsigned frame = 0;
            // The boot's language screen is the first screen that waits for input. When the player picked a language
            // with --language (the launcher shortcut already selects it), the game highlights that language, so one
            // confirm press satisfies the screen and the boot goes on without a language step.
            //
            // Sending the press blind (a fixed time after the boot) races the player's first seconds: on a slow boot
            // it could land before the screen, on a fast one long after. Instead the press waits for the screen: the
            // boot's scene counter (a data symbol of the region, see kLanguageScreenStageAddress) steps through its
            // start-up screens and holds a known value while the language screen waits, verified against dumps of the
            // whole guest RAM paired with the dumped display.
            // The language is preselected by the runtime's answer either way; the press only happens where the
            // region's symbol map names that counter.
            // The marker fires while the screen is still fading in and ignoring input, so the cross is pulsed (press
            // and release, each ~150 ms) until the screen answers and the stage moves on. A fresh press is what the
            // screen reads; a cross merely held since the fade-in never counts. The sequence is capped and sent once.
            constexpr std::uint64_t kLanguagePressMaxUs = 6000000;
            constexpr std::uint64_t kLanguagePulseUs = 9 * mhf::psp::kVblankPeriodUs;
            bool language_screen_handled = false;
            std::uint64_t language_press_deadline = 0;
            extra = [=]() mutable {
                const std::uint64_t now = rt->now_us();
                if (seconds > 0 && static_cast<double>(now) > seconds * 1e6) {
                    std::fprintf(stderr, "[mhfu] time limit reached\n");
                    rt->dump_threads();
                    rt->exit_program_from_host(0);
                }
                const std::uint32_t stage =
                    kLanguageScreenStageAddress ? rt->memory().load32(*kLanguageScreenStageAddress) : 0u;
                const bool language_screen_up =
                    kLanguageScreenStageAddress.has_value() && stage == kLanguageScreenStageValue;
                if (language_pick && !language_screen_handled && language_screen_up) {
                    language_screen_handled = true; // one press sequence: the screen answers and the boot continues
                    language_press_deadline = now + kLanguagePressMaxUs;
                }
                const bool answering_language_screen =
                    language_pick && language_screen_handled && language_screen_up && now < language_press_deadline;
                const bool press_language = answering_language_screen && (now / kLanguagePulseUs) % 2 == 0;
                // The pad state is refreshed on every poll while answering, including the released half: leaving it
                // untouched would keep the cross latched and the screen would never see a fresh press. Only while
                // answering, though: the frontend sets the player's own input on the same poll before this runs, so
                // writing here afterwards would throw it away and leave the controls dead.
                if (!script.empty() || answering_language_screen) {
                    mhf::psp::ControllerState pad;
                    for (const auto &p : script) {
                        const double t = static_cast<double>(now) / 1e6;
                        if (t < p.at_seconds || t >= p.at_seconds + p.duration) continue;
                        pad.buttons |= p.buttons;
                        if (p.stick_x != 0) pad.lx = static_cast<std::uint8_t>(128 + p.stick_x);
                        if (p.stick_y != 0) pad.ly = static_cast<std::uint8_t>(128 + p.stick_y);
                    }
                    if (press_language) pad.buttons |= mhf::psp::buttons::kCross;
                    pad.dpad_buttons = pad.buttons & (mhf::psp::buttons::kUp | mhf::psp::buttons::kDown |
                                                      mhf::psp::buttons::kLeft | mhf::psp::buttons::kRight);
                    mhf::psp::set_controller_state(*rt, pad);
                }
                // One dump per `dump_every` vblanks, even when the host is not polled on that exact vblank.
                const std::uint64_t slot = now / mhf::psp::kVblankPeriodUs / dump_every;
                if (dump_folder.empty() || slot == last_vblank || static_cast<double>(now) < dump_from * 1e6) return;
                last_vblank = slot;
                char name[32];
                std::snprintf(name, sizeof name, "frame_%06u.png", ++frame);
                mhf::psp::dump_display(*rt, dump_folder / name);
            };
        }
        // In a window the in-game menu can turn true weapon values on later, so they are looked after on every poll.
        if (true_weapon_values || (window && kTrueWeaponValuesMapped && !kFucomplete)) {
            // Headless runs then always have a host poll, so the kernel no longer reports a deadlock (kernel.cpp).
            extra = [rt = &runtime, previous = std::move(extra)]() {
                show_true_weapon_values(*rt);
                if (previous) previous();
            };
        }
        if (kGuildScalingMapped && (guild_quest_scaling || window)) {
            extra = [rt = &runtime, checked_at = std::uint64_t{0}, previous = std::move(extra)]() mutable {
                if (const std::uint64_t now = rt->now_us(); now - checked_at >= 200'000) {
                    checked_at = now;
                    update_guild_quest_scaling(*rt);
                }
                if (previous) previous();
            };
        }
        // In a window the in-game menu can turn quest auto-clear on later; poll after any scripted input is applied.
        if (quest_autoclear || (window && kQuestAutoclearMapped)) {
            extra = [rt = &runtime,
                     autoclear = mhf::mhfu::QuestAutoclear{{region::mh_quest_manager, region::mh_game_sys}},
                     previous = std::move(extra)]() mutable {
                if (previous) previous();
                if constexpr (kQuestAutoclearMapped) {
                    if (!quest_overlay_at(*rt, *region::mh_horn_songs)) {
                        autoclear.clear();
                        return;
                    }
                    if (autoclear.poll(rt->memory(), mhf::psp::controller_state(*rt).buttons, rt->now_us(),
                                       g_quest_autoclear.load())) {
                        std::fprintf(stderr, "[mhfu] quest auto-clear triggered\n");
                    }
                }
            };
        }
#if defined(MHF_HAS_FRONTEND)
        mhf::psp::Frontend frontend;
        if (!backend_name.empty()) {
            if (const auto parsed = mhf::psp::parse_graphics_backend(backend_name)) {
                frontend.set_graphics_backend(*parsed);
            } else {
                std::fprintf(stderr, "error: unknown --backend '%s' (vulkan, software)\n", backend_name.c_str());
                return 2;
            }
        }
        if (window && frontend.open(window_title(options.disc_image).c_str(), false, 2, !software, render_scale, fullscreen, smooth_textures, target_fps, keyboard, controller)) {
            frontend.set_controls_file(controls_file);
            frontend.set_friends_files(friends_file, friend_actions_file);
            if (!texture_pack.empty()) frontend.set_texture_pack(texture_pack, product_code, pack_mipmaps, anisotropy);
            frontend.set_shadow_textures({std::begin(kShadowAirTextures), std::end(kShadowAirTextures)},
                                         {std::begin(kShadowSolidTextures), std::end(kShadowSolidTextures)},
                                         {}); // caves go by the zones below
            frontend.set_shadow_cave_zones({std::begin(kShadowCaveZones), std::end(kShadowCaveZones)});
            frontend.set_shadow_haze_textures({std::begin(kShadowHazeTextures), std::end(kShadowHazeTextures)});
            frontend.set_shadow_zone_suns(shadow_zone_suns());
            frontend.set_shadow_zones({std::begin(kShadowZoneNames), std::end(kShadowZoneNames)}, shadow_zone_textures());
            frontend.set_shadow_zone_biomes(shadow_zone_biomes());
            frontend.set_shadow_zone_mist_profiles(shadow_zone_mist_profiles());
            frontend.set_material_registry(mhf::mhfu::material_registry_entries());
            frontend.set_hud(hud_size);
            frontend.set_widescreen(widescreen);
            const char *shadow_env = std::getenv("MHF_SHADOW"); // MHF_SHADOW=1 turns them on as --projected-shadows does
            frontend.set_shadows(projected_shadows || (shadow_env != nullptr && shadow_env[0] != '0'), whole_map_shadows, shadow_quality,
                                 shadow_darkness);
            frontend.set_enhanced_lighting(enhanced_lighting);
            frontend.set_vulkan_effects_mask(vulkan_effects_mask);
            frontend.set_aa_mode(aa_mode);
            frontend.set_fsr(fsr_mode, fsr_quality);
            if (frame_gen != -2) frontend.set_frame_gen(frame_gen);
            // The horn's songs over the quest HUD, read from the game a few times a second (horn_songs.hpp). The
            // in-game menu turns them on and off, so they are read even while off.
            g_gathering.input_blocked = [&frontend] { return frontend.game_input_blocked(); };
            runtime.register_call_filter("mh_modern_carving_animation_clear", &preserve_modern_carving_action);
            runtime.register_call_filter("mh_modern_carving_action_clear", &preserve_modern_carving_action);
            runtime.register_hook("mh_modern_carving_pose_choice", &choose_modern_carving_pose);
            runtime.register_call_filter("mh_modern_carving_animation_sample", &modern_carving_animation_sample);
            runtime.register_call_filter("mh_modern_carving_animation_update", &modern_carving_animation_update);
            frontend.offer_songs(horn_songs, mhf::overlay::parse_song_spot(horn_songs_place).value_or(mhf::overlay::SongSpot{}));
            extra = [&frontend, rt = &runtime, songs = mhf::mhfu::HornSongs{}, read_at = std::uint64_t{0},
                     poll_at = std::uint64_t{0}, previous = std::move(extra)]() mutable {
                const std::uint64_t now = rt->now_us();
                if (now - poll_at >= 8'000u) {
                    poll_at = now;
                    const auto &pad = mhf::psp::controller_state(*rt);
                    const bool in_quest_ovl = quest_overlay_at(*rt, region::mh_horn_songs.value_or(0));
                    if (in_quest_ovl) {
                        g_quest_timer_skip.poll(rt->memory(), pad.buttons, now,
                                                g_skip_quest_clear_timer.load(std::memory_order_relaxed));
                        g_infinite_consumables.poll(rt->memory(),
                                                    g_infinite_whetstone.load(std::memory_order_relaxed),
                                                    g_infinite_paintballs.load(std::memory_order_relaxed));
                        g_monster_tracker.poll(rt->memory(),
                                               g_quest_start_tracker.load(std::memory_order_relaxed),
                                               g_capturable_indicator.load(std::memory_order_relaxed));
                        frontend.set_game_input_suppressed(false);
                        frontend.set_game_button_overrides(0u, 0u);
                        frontend.set_game_text_input(false);
                    } else {
                        g_quest_timer_skip.clear();
                        g_infinite_consumables.clear(&rt->memory());
                        g_monster_tracker.clear();
                        g_damage_numbers.clear();
                        const std::uint32_t raw_btns = frontend.game_input_blocked() ? 0u : frontend.raw_buttons();
                        g_item_loadouts.poll_box_ui(rt->memory(), raw_btns, now,
                                                    g_item_pouch_loadouts.load(std::memory_order_relaxed));
                        if (g_item_loadouts.renaming()) {
                            using G = mhf::psp::Frontend::GameTextEvent::Kind;
                            for (const auto &ev : frontend.take_game_key_events()) {
                                if (ev.kind == G::Text) g_item_loadouts.handle_text_input(ev.text);
                                else if (ev.kind == G::Backspace) g_item_loadouts.handle_text_backspace();
                                else if (ev.kind == G::Enter) g_item_loadouts.handle_text_confirm(now);
                                else if (ev.kind == G::Escape) g_item_loadouts.handle_text_cancel();
                            }
                        }
                        frontend.set_game_input_suppressed(g_item_loadouts.suppress_game_input());
                        frontend.set_game_button_overrides(g_item_loadouts.game_button_clear_mask(),
                                                           g_item_loadouts.game_button_force_mask());
                        frontend.set_game_text_input(g_item_loadouts.renaming());
                    }
                }
                if (now - read_at >= 50'000) {
                    read_at = now;
                    frontend.set_song_panel(songs.read(*rt));
                    auto sprites = g_gathering.sprites(*rt);
                    auto text = sprites.empty() ? g_gathering.hint(*rt) : std::string{};
                    frontend.set_game_hint(std::move(text), std::move(sprites));
                }
                if (previous) previous();
            };
            const bool sharpness_draws_mapped = std::ranges::all_of(kSharpnessDraws, [&](std::string_view name) {
                return std::ranges::any_of(programs.front()->call_patches, [&](const auto &patch) { return patch.name == name; });
            });
            if (kSharpnessMapped && sharpness_draws_mapped) {
                g_sharpness_frontend = &frontend;
                g_better_sharpness = better_sharpness;
                for (const char *name : kSharpnessDraws) runtime.register_call_filter(name, &replace_sharpness_draw);
                frontend.add_game_option({"betterSharpness", "Better sharpness gauge",
                                          "Shows how much of each sharpness tier is left during a quest.",
                                          false, better_sharpness ? 1 : 0, 0, 1, 1, "",
                                          [](int v) { g_better_sharpness = v != 0; }, "Combat & HUD"});
                frontend.add_game_option({"damageNumbers", "Floating damage numbers",
                                          "Shows World/Rise/Wilds-style floating damage numbers when hitting monsters.",
                                          false, g_damage_numbers_enabled.load() ? 1 : 0, 0, 1, 1, "",
                                          [](int v) {
                                              g_damage_numbers_enabled = v != 0;
                                              if (v == 0) g_damage_numbers.clear();
                                          }, "Combat & HUD"});
                frontend.add_game_option({"capturableIndicator", "Capturable monster indicator",
                                          "Turns a capturable large monster's minimap dot cyan instead of pink.",
                                          false, g_capturable_indicator.load() ? 1 : 0, 0, 1, 1, "",
                                          [](int v) { g_capturable_indicator = v != 0; }, "Combat & HUD"});
                frontend.add_game_option({"questStartTracker", "Quest-start monster tracker (60s)",
                                          "Reveals large monsters on the map for the first minute of each quest.",
                                          false, g_quest_start_tracker.load() ? 1 : 0, 0, 1, 1, "",
                                          [](int v) { g_quest_start_tracker = v != 0; }, "Combat & HUD"});
                extra = [&frontend, &runtime, last_frame = std::uint64_t{0},
                         shown = std::optional<mhf::mhfu::Sharpness>{}, previous = std::move(extra)]() mutable {
                    if (previous) previous();
                    if (!g_better_sharpness) {
                        if (shown) frontend.set_hud_bar(std::nullopt);
                        shown.reset();
                        last_frame = 0;
                        return;
                    }
                    // SetFrameBuf counts game frames. Interpolated frames reuse the last painted bar.
                    const std::uint64_t frame = mhf::psp::display_state(runtime).frames;
                    if (frame == last_frame) return;
                    last_frame = frame;
                    const auto gauge = quest_overlay_at(runtime, region::mh_horn_songs.value_or(0)) ?
                                       mhf::mhfu::read_sharpness(runtime.memory(), kSharpnessSymbols) : std::nullopt;
                    if (gauge != shown) {
                        shown = gauge;
                        frontend.set_hud_bar(gauge ? std::optional(sharpness_bar(*gauge)) : std::nullopt);
                    }
                };
            }
            if (region::mh_gathering_probe && region::mh_gathering_interact) {
                frontend.add_game_option({"gatheringAssistance", "Gathering assistance",
                    "Shows nearby targets; Circle selects a usable pickaxe, bug net, or bait.",
                    false, g_gathering.indicators && g_gathering.automatic_tools ? 1 : 0, 0, 1, 1, "",
                    [&load_gathering_icons](int v) {
                        if (v != 0) load_gathering_icons();
                        g_gathering.indicators = g_gathering.automatic_tools = v != 0;
                    }, "Gathering & Carving"});
                frontend.add_game_option({"infiniteGatheringTools", "Infinite gathering tools",
                    "Mine, catch bugs, and fish without carrying pickaxes, bug nets, or bait.",
                    false, g_gathering.infinite_tools ? 1 : 0, 0, 1, 1, "",
                    [&load_gathering_icons](int v) {
                        if (v != 0) load_gathering_icons();
                        g_gathering.infinite_tools = v != 0;
                    }, "Gathering & Carving"});
                frontend.add_game_option({"questBoxIcons", "Quest camp box icons",
                    "Shows contextual icons near the camp Blue Supply Box and Red Delivery Box (with a red X when carrying nothing to deliver).",
                    false, g_gathering.quest_box_icons ? 1 : 0, 0, 1, 1, "",
                    [&load_gathering_icons](int v) {
                        if (v != 0) load_gathering_icons();
                        g_gathering.quest_box_icons = v != 0;
                    }, "Gathering & Carving"});
                frontend.add_game_option({"modernCarving", "Modern carving",
                    "Hold Circle to repeat gathering, carving, mining, and bug-catching.",
                    false, g_gathering.modern_carving ? 1 : 0, 0, 1, 1, "",
                    [](int v) { g_gathering.modern_carving = v != 0; }, "Gathering & Carving"});
            }
            if constexpr (kCarveInvulnMapped) {
                frontend.add_game_option({"invulnerableCarveQuest", "Invulnerable post-quest carving",
                    "Ignores hits, roars and wind while carving after Quest Clear.",
                    false, g_invulnerable_carve_quest.load() ? 1 : 0, 0, 1, 1, "",
                    [](int v) { g_invulnerable_carve_quest = v != 0; }, "Gathering & Carving"});
            }
            auto qol_painter = std::make_shared<mhf::overlay::Painter>(std::filesystem::path(argv[0]).parent_path() / "fonts");
            extra = [&frontend, rt = &runtime, qol_painter, previous = std::move(extra),
                     shown = std::optional<mhf::mhfu::QuestMarker>{},
                     image = std::shared_ptr<const std::vector<std::uint32_t>>{},
                     qol_pool = std::array<std::shared_ptr<std::vector<std::uint32_t>>, 2>{},
                     qol_overlay_active = false,
                     hud_drawn_at = std::uint64_t{0}]() mutable {
                if (previous) previous();
                // Acquire a reusable ping-pong overlay buffer (zero steady-state multi-MB heap churn).
                auto acquire_buf = [&](std::size_t pixels, bool zero_now) {
                    std::shared_ptr<std::vector<std::uint32_t>> chosen;
                    for (auto &slot : qol_pool) {
                        if (!slot) {
                            slot = std::make_shared<std::vector<std::uint32_t>>();
                            chosen = slot;
                            break;
                        }
                        if (slot.use_count() == 1) {
                            chosen = slot;
                            break;
                        }
                    }
                    if (!chosen) chosen = std::make_shared<std::vector<std::uint32_t>>();
                    if (zero_now) chosen->assign(pixels, 0u);
                    return chosen;
                };
                const std::uint64_t now = rt->now_us();
                // Publish semantic world-space dynamic lights (elemental hit flashes + boss auras) to Vulkan
                // throttled to 125 Hz (8 ms) matching MonsterTracker to avoid thousands of mutex locks/sec.
                static std::uint64_t s_last_sem_us = 0u;
                static std::uint32_t s_prev_sem_lights = 1u;
                if (now - s_last_sem_us >= 8'000u) {
                    s_last_sem_us = now;
                    mhf::psp::SemanticSceneFrame sem{};
                    const float t_sec = static_cast<float>(now % 60'000'000u) * 1e-6f;
                    {
                        std::lock_guard<std::mutex> lock(g_hit_flash_mutex);
                        constexpr std::uint64_t kFlashLifeUs = 240'000u;
                        std::size_t dst = 0;
                        for (std::size_t i = 0; i < g_hit_flashes.size(); ++i) {
                            const auto &hf = g_hit_flashes[i];
                            if (now < hf.birth_us || now - hf.birth_us >= kFlashLifeUs) continue;
                            g_hit_flashes[dst++] = hf;
                            if (sem.light_count < mhf::psp::SemanticSceneFrame::kMaxLights) {
                                const float age = static_cast<float>(now - hf.birth_us) / static_cast<float>(kFlashLifeUs);
                                const float fade = (1.0f - age) * (1.0f - age);
                                auto &pl = sem.lights[sem.light_count++];
                                pl.world_pos[0] = hf.world_pos[0];
                                pl.world_pos[1] = hf.world_pos[1];
                                pl.world_pos[2] = hf.world_pos[2];
                                pl.radius = hf.radius;
                                pl.color[0] = hf.color[0];
                                pl.color[1] = hf.color[1];
                                pl.color[2] = hf.color[2];
                                pl.intensity = hf.peak_intensity * fade;
                            }
                        }
                        g_hit_flashes.resize(dst);
                    }
                    if (g_monster_tracker.in_active_quest()) {
                        const std::uint16_t parea = g_monster_tracker.player_area();
                        for (const auto &m : g_monster_tracker.large_monsters()) {
                            if (m.area != parea || m.hp <= 0) continue;
                            if (sem.light_count >= mhf::psp::SemanticSceneFrame::kMaxLights) break;
                            // Species-aware subtle atmospheric monster aura lights (MHFU species IDs).
                            float rgb[3]{0.0f, 0.0f, 0.0f};
                            float rad = 0.0f, inten = 0.0f;
                            const float pulse = 0.85f + 0.15f * std::sin(t_sec * 5.2f);
                            switch (m.species_id) {
                            case 46u: // Lunastra
                            case 50u: // Teostra
                                rgb[0] = 1.00f; rgb[1] = 0.38f; rgb[2] = 0.08f; rad = 460.0f; inten = 0.95f * pulse; break;
                            case 35u: // Kirin
                            case 15u: // Khezu
                            case 29u: // Red Khezu
                                rgb[0] = 0.35f; rgb[1] = 0.78f; rgb[2] = 1.00f; rad = 440.0f; inten = 0.90f * pulse; break;
                            case 16u: // Fatalis
                            case 26u: // Crimson Fatalis
                            case 53u: // Akantor
                                rgb[0] = 1.00f; rgb[1] = 0.28f; rgb[2] = 0.08f; rad = 520.0f; inten = 0.95f * pulse; break;
                            case 47u: // White Fatalis
                                rgb[0] = 0.95f; rgb[1] = 0.20f; rgb[2] = 0.32f; rad = 520.0f; inten = 0.95f * pulse; break;
                            case 69u: // Ukanlos
                                rgb[0] = 0.50f; rgb[1] = 0.85f; rgb[2] = 1.00f; rad = 480.0f; inten = 0.80f * pulse; break;
                            case 45u: // Chameleos
                                rgb[0] = 0.72f; rgb[1] = 0.24f; rgb[2] = 0.96f; rad = 420.0f; inten = 0.75f * pulse; break;
                            default:
                                break;
                            }
                            if (inten > 0.0f) {
                                auto &pl = sem.lights[sem.light_count++];
                                pl.world_pos[0] = m.pos[0];
                                pl.world_pos[1] = m.pos[1] + 95.0f;
                                pl.world_pos[2] = m.pos[2];
                                pl.radius = rad;
                                pl.color[0] = rgb[0];
                                pl.color[1] = rgb[1];
                                pl.color[2] = rgb[2];
                                pl.intensity = inten;
                            }
                        }
                    }
                    if (sem.light_count != 0u || s_prev_sem_lights != 0u) {
                        frontend.set_semantic_frame(sem);
                        s_prev_sem_lights = sem.light_count;
                    }
                }
                const bool show_skip = g_skip_quest_clear_timer.load(std::memory_order_relaxed) && g_quest_timer_skip.can_skip();
                if (g_monster_tracker.in_active_quest() || show_skip) {
                    const bool show_dmg = g_damage_numbers_enabled.load(std::memory_order_relaxed) && g_damage_numbers.active_count() > 0u;
                    if (!show_dmg && !show_skip) {
                        if (qol_overlay_active || image) {
                            qol_overlay_active = false;
                            image.reset();
                            frontend.set_game_overlay(nullptr);
                        }
                    } else if (now - hud_drawn_at >= 33'000u) {
                        hud_drawn_at = now;
                        if (show_skip && !show_dmg) {
                            const auto [ow, oh] = frontend.overlay_size();
                            auto buf = acquire_buf(static_cast<std::size_t>(ow) * static_cast<std::size_t>(oh), false);
                            qol_painter->begin(*buf, ow, oh, static_cast<float>(ow) / 480.0f);
                            g_quest_timer_skip.render_card(*qol_painter, g_gathering.language);
                            qol_painter->end();
                            image = buf;
                            qol_overlay_active = true;
                            frontend.set_game_overlay(image, ow, oh);
                        } else {
                            auto buf = acquire_buf(480u * 272u, !show_skip);
                            if (show_skip) {
                                qol_painter->begin(*buf, 480, 272, 1.0f);
                                g_quest_timer_skip.render_card(*qol_painter, g_gathering.language);
                                qol_painter->end();
                            }
                            if (show_dmg) {
                                const mhf::mhfu::CameraProjection cam{
                                    g_monster_tracker.player_pos(),
                                    g_camera_yaw.load(std::memory_order_relaxed),
                                    frontend.game_aspect(),
                                    g_camera_yaw_valid.load(std::memory_order_relaxed),
                                };
                                g_damage_numbers.render(*buf, cam, now);
                            }
                            image = buf;
                            qol_overlay_active = true;
                            frontend.set_game_overlay(image, 480, 272);
                        }
                    }
                    shown.reset();
                    return;
                }
                if (g_item_pouch_loadouts.load(std::memory_order_relaxed) && g_item_loadouts.box_open(now)) {
                    if (now - hud_drawn_at >= 33'000u) {
                        hud_drawn_at = now;
                        const auto [ow, oh] = frontend.overlay_size();
                        auto buf = acquire_buf(static_cast<std::size_t>(ow) * static_cast<std::size_t>(oh), false);
                        qol_painter->begin(*buf, ow, oh, static_cast<float>(ow) / 480.0f);
                        const bool drew = g_item_loadouts.render_box_ui(*qol_painter, rt->memory(), now);
                        qol_painter->end();
                        if (drew) {
                            image = buf;
                            qol_overlay_active = true;
                            frontend.set_game_overlay(image, ow, oh);
                        }
                    }
                    shown.reset();
                    return;
                }
                if (qol_overlay_active) {
                    qol_overlay_active = false;
                    image.reset();
                    frontend.set_game_overlay(nullptr);
                }
                const auto marker = g_key_quest_markers ? g_quest_markers.marker() : std::nullopt;
                if (marker != shown) {
                    shown = marker;
                    image = marker ? std::make_shared<const std::vector<std::uint32_t>>(mhf::mhfu::key_quest_pixels(*marker)) : nullptr;
                    frontend.set_game_overlay(image);
                }
            };
            if (key_quests_mapped) {
                frontend.add_game_option({"keyQuestMarkers", "Show key quest markers",
                                          "A gold key beside Village and Guild Hall key quests, including completed quests.",
                                          false, g_key_quest_markers ? 1 : 0, 0, 1, 1, "",
                                          [](int v) { g_key_quest_markers = v != 0; }, "Quests & Menus"});
            }
            // The enhancements the in-game menu changes while playing; the launcher keeps what is chosen there.
            const auto percent = [](float speed) { return static_cast<int>(std::lround(speed * 100.0f)); };
            if (kTrueWeaponValuesMapped && !kFucomplete) {
                frontend.add_game_option({"trueWeaponValues", "Show true weapon values",
                                          "Displays attack and element without the game's display multipliers.", false,
                                          g_true_weapon_values ? 1 : 0, 0, 1, 1, "",
                                          [](int v) { g_true_weapon_values = v != 0; }, "Quests & Menus"});
            }
            frontend.add_game_option({"fastSupplyBox", "Fast supply box",
                                      "Shortens the delay between items taken from the supply box.",
                                      false, g_fast_supply_box ? 1 : 0, 0, 1, 1, "",
                                      [](int v) { g_fast_supply_box = v != 0; }, "Quests & Menus"});
            if constexpr (kGuildScalingMapped) {
                frontend.add_game_option(
                    {"guildQuestScaling", "Dynamic Guild quest scaling",
                     "Scales large-monster HP and part stagger in Guild quests to the active hunter count (1-4 players).",
                     false, g_guild_quest_scaling ? 1 : 0, 0, 1, 1, "",
                     [](int v) { g_guild_quest_scaling = v != 0; }, "Quests & Menus"});
            }
            if constexpr (kQuestAutoclearMapped) {
                frontend.add_game_option({"questAutoclear", "Quest auto-clear",
                                          "Hold L + R + Select for 2 seconds during a quest to complete it.",
                                          false, g_quest_autoclear ? 1 : 0, 0, 1, 1, "",
                                          [](int v) { g_quest_autoclear = v != 0; }, "Quests & Menus"});
            }
            frontend.add_game_option({"skipQuestClearTimer", "Skip post-quest countdown",
                                      "Hold Select after Quest Clear to fast-forward the 60-second return timer.",
                                      false, g_skip_quest_clear_timer.load() ? 1 : 0, 0, 1, 1, "",
                                      [](int v) { g_skip_quest_clear_timer = v != 0; }, "Quests & Menus"});
            frontend.add_game_option({"infiniteWhetstone", "Infinite whetstone",
                                      "Sharpen without consuming Whetstones (supplies a temporary Whetstone if none carried).",
                                      false, g_infinite_whetstone.load() ? 1 : 0, 0, 1, 1, "",
                                      [](int v) { g_infinite_whetstone = v != 0; }, "Items & Crafting"});
            frontend.add_game_option({"infinitePaintballs", "Infinite paintballs",
                                      "Throw Paintballs without consuming them (supplies a temporary Paintball if none carried).",
                                      false, g_infinite_paintballs.load() ? 1 : 0, 0, 1, 1, "",
                                      [](int v) { g_infinite_paintballs = v != 0; }, "Items & Crafting"});
            frontend.add_game_option({"comboBooksFromBox", "Combo books from item box",
                                      "Guarantees 100% combine success once you own all 5 Books of Combos (box or pouch).",
                                      false, g_combo_books_from_box.load() ? 1 : 0, 0, 1, 1, "",
                                      [](int v) { g_combo_books_from_box = v != 0; }, "Items & Crafting"});
            frontend.add_game_option({"itemPouchLoadouts", "Hunter loadouts (Item & Armor sets)",
                                      "Press Select in your House or Guild Hall Item Box to save and load up to 5 Item & Armor Sets.",
                                      false, g_item_pouch_loadouts.load() ? 1 : 0, 0, 1, 1, "",
                                      [](int v) { g_item_pouch_loadouts = v != 0; }, "Items & Crafting"});
            {
                auto selected_slot = std::make_shared<std::size_t>(0u);
                frontend.add_game_action({"Loadout slot", "Choose which item pouch preset slot (1-5) to save or load.",
                                          "itemPouchLoadouts", "Item Pouch Loadouts",
                                          {"Slot 1", "Slot 2", "Slot 3", "Slot 4", "Slot 5"}, 0, {},
                                          [selected_slot](int v) -> std::string {
                                              *selected_slot = static_cast<std::size_t>(std::clamp(v, 0, 4));
                                              return g_item_loadouts.has_preset(*selected_slot)
                                                         ? "Slot " + std::to_string(*selected_slot + 1) + " is saved."
                                                         : "Slot " + std::to_string(*selected_slot + 1) + " is empty.";
                                          }});
                frontend.add_game_action({"Save current pouch", "Stores your current pouch layout into the selected slot (Village/Hall only).",
                                          "itemPouchLoadouts", "Item Pouch Loadouts", {}, 0,
                                          [rt = &runtime]() { return g_item_loadouts.can_use_loadouts(rt->memory()); },
                                          [rt = &runtime, selected_slot](int) -> std::string {
                                              return g_item_loadouts.save_preset(rt->memory(), *selected_slot).message;
                                          }});
                frontend.add_game_action({"Load from item box", "Deposits current pouch to box and withdraws the saved preset (Village/Hall only).",
                                          "itemPouchLoadouts", "Item Pouch Loadouts", {}, 0,
                                          [rt = &runtime, selected_slot]() {
                                              return g_item_loadouts.can_use_loadouts(rt->memory()) &&
                                                     g_item_loadouts.has_preset(*selected_slot);
                                          },
                                          [rt = &runtime, selected_slot](int) -> std::string {
                                              return g_item_loadouts.apply_preset(rt->memory(), *selected_slot).message;
                                          }});
            }
            {
                frontend.add_game_option({"analogCamera", "Analog camera",
                                          "The right stick turns and tilts the camera in proportion to how far it is pushed.",
                                          false, g_analog_camera ? 1 : 0, 0, 1, 1, "",
                                          [](int v) { g_analog_camera = v != 0; }, "Camera"});
                frontend.add_game_option({"analogCameraTurnSpeed", "Camera turn speed", "100% matches the D-pad.", true,
                                          percent(g_turn_speed), 50, 200, 10, "analogCamera",
                                          [](int v) { g_turn_speed = static_cast<float>(v) / 100.0f; }, "Camera"});
                frontend.add_game_option({"analogCameraTiltSpeed", "Camera tilt speed",
                                          "Tilt speed at full stick deflection.",
                                          true, percent(g_tilt_speed), 50, 200, 10, "analogCamera",
                                          [](int v) { g_tilt_speed = static_cast<float>(v) / 100.0f; }, "Camera"});
                frontend.add_game_option({"mouseCamera", "Mouse camera",
                                          "The mouse controls the camera and bow and bowgun aiming. Press Esc to release the mouse.", false,
                                          g_mouse_camera ? 1 : 0, 0, 1, 1, "analogCamera",
                                          [](int v) { g_mouse_camera = v != 0; }, "Camera"});
                frontend.add_game_option({"mouseCameraSpeed", "Mouse sensitivity", "Camera sensitivity to mouse movement.",
                                          true, percent(g_mouse_speed), 25, 300, 25, "mouseCamera",
                                          [](int v) { g_mouse_speed = static_cast<float>(v) / 100.0f; }, "Camera"});
                // The mouse is held in the window while it moves the camera: both switches on.
                frontend.set_mouse_look([] { return g_analog_camera.load() && g_mouse_camera.load(); });
            }
            // Widescreen: the shape the frontend works out from the window reaches the game's camera at every poll.
            extra = [rt = &runtime, fe = &frontend, previous = std::move(extra)]() {
                keep_camera_aspect(*rt, fe->game_aspect());
                if constexpr (kFucomplete) publish_fog_camera(*rt, *fe);
                if (previous) previous();
            };
            if constexpr (kFucomplete) {
                const char *probe = std::getenv("MHF_NATIVE_CAMERA_PROBE");
                if (!software && probe && probe[0] == '1' && region::mh_render_camera_ptr) {
                    g_render_camera_frontend = &frontend;
                    runtime.register_hook("mh_render_camera_inputs", &capture_render_camera_inputs);
                    runtime.register_hook("mh_render_camera_scene", &publish_render_camera_inputs);
                    if (region::mh_render_actor_root_caller) {
                        runtime.register_hook("mh_render_actor_root", &publish_render_actor_root);
                        runtime.register_hook("mh_render_actor_palette", &tag_render_actor_palette);
                    }
                    if (const char *parity = std::getenv("MHF_NATIVE_CHANNEL_PARITY");
                        parity && parity[0] == '1' && region::mh_render_actor_channel) {
                        runtime.register_call_filter("mh_render_actor_channel_probe", &check_render_actor_channel);
                        runtime.register_hook("mh_render_actor_local", &check_render_actor_local);
                    }
                }
            }
            frontend.attach(runtime, extra);
        } else if (window) {
            // A player asked for a window: never keep running invisibly.
            std::fprintf(stderr, "error: the game window could not be opened (see the messages above)\n");
            return 3;
        } else if (extra) {
            runtime.kernel_host_poll(extra);
        }
#else
        (void)keyboard; // only the windowed frontend maps the keyboard and the controller
        (void)controller;
        (void)controls_file;
        (void)friends_file;
        (void)friend_actions_file;
        (void)horn_songs;
        (void)horn_songs_place;
        if (window) std::fprintf(stderr, "[mhfu] built without the SDL frontend; running headless\n");
        if (extra) runtime.kernel_host_poll(extra);
#endif
        return runtime.run(*programs[0], "disc0:/PSP_GAME/SYSDIR/EBOOT.BIN");
    } catch (const std::exception &e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
