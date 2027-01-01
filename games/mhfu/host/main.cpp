// Freedom Unite host: runs the recompiled game against the player's own ISO (docs/06-mhfu-module.md).
//
// usage: mhfu --iso <image.iso> --exe <decrypted executable> [--trace] [--memstick <dir>]
//             [--window] [--auto-dialogs] [--dump-frames <dir> [--dump-every N] [--dump-from S]] [--seconds S] [--quiet-overlays]
//             [--input "<seconds>:<button>,..."] [--name <text>] [--software] [--backend vulkan|software] [--scale N] [--fullscreen]
//             [--smooth-textures] [--texture-pack <folder> [--pack-mipmaps] [--anisotropy 1|2|4|8|16]] [--fps auto|0|30..360] [--hud-size 50-100] [--widescreen] [--true-weapon-values] [--fast-supply-box] [--quest-autoclear]
//             [--smithy-browse [--smithy-layout]] [--smithy-trees]
//             [--perf-overlay 0-6 [--perf-overlay-level 0-3]
//              [--perf-overlay-size 20-140] [--perf-overlay-saturation 0-100] [--perf-overlay-opacity 0-100]
//              [--perf-overlay-kernel-metrics 0|1]]
//             [--analog-camera [--analog-camera-turn-speed 50-200] [--analog-camera-tilt-speed 50-200]]
//             [--mouse-camera [--mouse-camera-speed 25-300]]
//             [--gathering-cues 0-2] [--gathering-indicators] [--auto-gathering-tools] [--modern-carving] [--invulnerable-carve-quest]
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

#include "crash/crash_handler.hpp"
#include "gathering.hpp"
#include "gathering_game_art.hpp"
#include "mining_cracks.hpp"
#include "texture_pack.hpp"
#include "graphics_levels.hpp"
#include "vulkan_effects.hpp"
#include "mhf/psp/abi.hpp"
#include "mhf/psp/frame_dump.hpp"
#include "mhf/psp/generated.hpp"
#include "mhf/psp/host.hpp"
#include "mhf/psp/runtime.hpp"
#include "mhf/psp/trace.hpp"
#include "iso9660.hpp"
#include "key_quests.hpp"
#include "kitchen_effects.hpp"
#include "param_sfo.hpp"

#include "host/keymap.hpp"
#include "host/padmap.hpp"
#include "guild_scaling.hpp"

#if !__has_include("mhfu_region_data.hpp")
#error "mhfu_region_data.hpp is missing from MHF_MHFU_GENERATED: re-run games/mhfu/tools/prepare.py"
#endif
#include "mhfu_region_data.hpp" // generated from this release's regions/<disc>/symbols.toml [data]
#include "backward_roll.hpp"
#include "carve_invulnerability.hpp"
#include "combo_books.hpp"
#include "damage_numbers.hpp"
#include "infinite_consumables.hpp"
#include "item_loadouts.hpp"
#include "monster_tracker.hpp"
#include "quest_autoclear.hpp"
#include "quest_player.hpp"
#include "quest_timer_skip.hpp"
#include "smithy_tree.hpp"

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
// The stick that points at the loadout panel's radial slots: whichever of the host's two is pushed further.
mhf::mhfu::LoadoutStick box_stick(const mhf::psp::ControllerState &pad) {
    using namespace mhf::psp::buttons;
    const float lx = (static_cast<float>(pad.lx) - 128.0f) / 127.0f, ly = (static_cast<float>(pad.ly) - 128.0f) / 127.0f;
    const bool left = std::hypot(lx, ly) > std::hypot(pad.right_stick_x, pad.right_stick_y);
    return {left ? lx : pad.right_stick_x, left ? ly : pad.right_stick_y,
            pad.buttons & ~pad.dpad_buttons & (kUp | kDown | kLeft | kRight)};
}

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
std::atomic<bool> g_backward_roll{false};
void on_post_attack_roll_angle(Runtime &rt, Context &ctx) {
    if (mhf::mhfu::apply_backward_roll_redirect(rt.memory(), ctx.gpr[17], ctx.gpr[16],
                                                g_backward_roll.load(std::memory_order_relaxed))) {
        ctx.gpr[16] = mhf::mhfu::kBackwardRollForward;
        ctx.gpr[2] = mhf::mhfu::kBackwardRollForward;
    }
}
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

struct WorldDrawScope {
    std::uint32_t begin{}, object{}, target{};
    std::uint64_t source{};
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
bool g_smithy_browse = false;
// The weapon tree (--smithy-trees): the list hooks tell it which list is on screen.
std::atomic<bool> g_smithy_trees{false};
mhf::mhfu::KitchenOverlayState g_kitchen_effects{};
mhf::mhfu::SmithyTree g_smithy_tree{
    {region::mh_game_sys, region::mh_weapon_forge_recipes, region::mh_blademaster_upgrades, region::mh_gunner_upgrades,
     region::mh_blademaster_weapons, region::mh_gunner_weapons, region::mh_weapon_model_classes,
     region::mh_weapon_attack_multipliers, region::mh_sharpness_class_rows, region::mh_sharpness_rows,
     region::mh_armor_forge_recipes, region::mh_skill_activations, region::mh_item_table, std::nullopt, std::nullopt},
    region::mh_resource_manager};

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
    if (g_smithy_trees.load(std::memory_order_relaxed)) {
        g_smithy_tree.mark_list(list, &seen == &g_smithy_improve_info, rt.now_us());
        // In model control the tree moves the model through the game's stick: the list reads it as centred.
        if constexpr (region::mh_pad_input) {
            psprecomp::GuestMemory &memory = rt.memory();
            const std::uint32_t pad = memory.load32(*region::mh_pad_input);
            if (g_smithy_tree.model_up() && memory.contains(pad, 5)) {
                memory.store8(pad + 2, std::uint8_t{0});
                memory.store8(pad + 4, std::uint8_t{0});
            }
        }
    }
    if (!g_smithy_browse) return;
    refresh_smithy_info(rt, ctx, list, setup, seen);
    if (!g_smithy_layout) return;
    // Info only: its skill page (X again) keeps the game's own layout.
    const bool info_open = rt.memory().load8(list + kSmithyListInfoLevel) == 1;
    update_smithy_layout(rt, info_open);
    if (info_open) page_smithy_info_with_stick(rt, list);
}

// The weapon tree's extra forge row (SmithyTree::place_extra_row), filled in by the game's own functions as its list
// builder does: price, name, and whether it can be forged now (every material, the zenny and room in the box).
void serve_smithy_extra_row(Runtime &rt, Context &ctx) {
    if constexpr (region::mh_smithy_forge_price && region::mh_smithy_armor_list_build && region::mh_equipment_name &&
                  region::mh_recipe_status && region::mh_box_free_slot && region::mh_equipment_sys &&
                  region::mh_game_sys) {
        using Want = mhf::mhfu::SmithyTree::ExtraRowWant;
        const auto [want, row, spot] = g_smithy_tree.take_extra_row();
        if (want == Want::kNothing) return;
        psprecomp::GuestMemory &memory = rt.memory();
        const std::uint32_t list = ctx.gpr[4];
        const auto call = [&](std::uint32_t function, std::uint32_t a0, std::uint32_t a1, std::uint32_t a2,
                              std::uint32_t a3) {
            Context c = ctx;
            c.gpr[4] = a0;
            c.gpr[5] = a1;
            c.gpr[6] = a2;
            c.gpr[7] = a3;
            rt.call(c, function);
            return c.gpr[2];
        };
        // The armor list shows one part at a time: the game's builder fills it again for another part.
        const auto aim = [&](std::uint8_t type, std::uint8_t cls) {
            if (g_smithy_tree.aim_armor_list(memory, list, type, cls)) call(*region::mh_smithy_armor_list_build, list, 0u, 0u, 0u);
        };
        if (want == Want::kDrop) return g_smithy_tree.drop_extra_row(memory, list);
        if (want == Want::kRestore) {
            g_smithy_tree.drop_extra_row(memory, list);
            aim(spot.type, spot.cls);
            return g_smithy_tree.put_list_spot(memory, list, spot.page, spot.cursor);
        }
        if (row.type < mhf::mhfu::kArmorParts) {
            aim(row.type, 0u);
            if (g_smithy_tree.focus_list_row(memory, list, row.type, row.id)) return;
        }
        constexpr std::uint32_t kZenny = 0x696F0u; // GameSys: u32, the hunter's zenny
        const std::uint32_t equipment = memory.load32(*region::mh_equipment_sys);
        const std::uint32_t game_sys = memory.load32(*region::mh_game_sys);
        mhf::mhfu::SmithyTree::ExtraRowFields fields;
        fields.price = call(*region::mh_smithy_forge_price, list, row.type, row.id, 0u);
        fields.name = call(*region::mh_equipment_name, equipment, row.type, row.id, 0u);
        const std::uint32_t table = row.type < mhf::mhfu::kArmorParts ? 0u : 1u; // the armor or the weapon recipes
        const bool ready = (call(*region::mh_recipe_status, equipment, table, row.recipe, 0u) & 0xFFu) == 2u;
        const bool box_full = (call(*region::mh_box_free_slot, game_sys, 0u, 0u, 0u) & 0xFFFFu) == 0xFFFFu;
        fields.state = ready && !box_full && memory.load32(game_sys + kZenny) >= fields.price ? 0u : 1u;
        g_smithy_tree.place_extra_row(memory, list, row, fields);
    } else {
        (void)rt;
        (void)ctx;
    }
}

void on_smithy_create_list_update(Runtime &rt, Context &ctx) {
    if constexpr (kSmithyBrowseMapped) {
        on_smithy_list_update(rt, ctx, *region::mh_smithy_create_info_setup, g_smithy_create_info);
        if (g_smithy_trees.load(std::memory_order_relaxed) &&
            village_overlay_at(rt, *region::mh_smithy_create_info_setup)) {
            serve_smithy_extra_row(rt, ctx);
        }
    }
}

void on_smithy_improve_list_update(Runtime &rt, Context &ctx) {
    if constexpr (kSmithyBrowseMapped) on_smithy_list_update(rt, ctx, *region::mh_smithy_improve_info_setup, g_smithy_improve_info);
}

// Hook on mh_smithy_model_update(Model*): the left stick turns Info's pages while the layout is on, so the hidden weapon
// model must not turn with it (it would come back turned): the stick reads as centred for the model.
// Hook on mh_smithy_menu_update(List*), the smithy's state machine: the weapon tree follows it and presses the game's
// decide/cancel buttons when it drives the game (into the list after a SELECT hold, and through cross-list buys).
void on_smithy_menu_update(Runtime &rt, Context &ctx) {
    if constexpr (kSmithyBrowseMapped && region::mh_pad_pressed) {
        if (!g_smithy_trees.load(std::memory_order_relaxed) ||
            !village_overlay_at(rt, *region::mh_smithy_create_info_setup)) {
            return;
        }
        psprecomp::GuestMemory &memory = rt.memory();
        if (const std::uint32_t press = g_smithy_tree.menu_frame(memory, ctx.gpr[4], rt.now_us()); press != 0u) {
            memory.store32(*region::mh_pad_pressed, memory.load32(*region::mh_pad_pressed) | press);
        }
    } else {
        (void)rt;
        (void)ctx;
    }
}

void on_smithy_model_update(Runtime &rt, Context &ctx) {
    if constexpr (kSmithyBrowseMapped && region::mh_pad_input) {
        if (g_smithy_trees.load(std::memory_order_relaxed)) {
            g_smithy_tree.drive_model(rt.memory(), ctx.gpr[4], rt.memory().load32(*region::mh_pad_input));
        }
    }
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
    {region::mh_game_sys, region::mh_resource_manager, region::mh_blademaster_weapons, region::mh_gunner_weapons,
     region::mh_weapon_model_classes, region::mh_item_table}};
mhf::mhfu::MonsterTracker g_monster_tracker{
    {region::mh_game_sys, region::mh_player_manager, region::mh_enemy_manager, region::mh_enemy_species_table,
     region::mh_quest_manager}};
mhf::mhfu::DamageNumbers g_damage_numbers;
// The in-quest radial menu (radial_sets.hpp): its sets are kept by g_item_loadouts, its items used by g_gathering.
// While it is up the right stick points at its slots, so the camera hooks leave the stick alone.
std::atomic<bool> g_radial_menu{true};
mhf::mhfu::RadialWheel g_radial_wheel;
bool g_radial_steering = false;
constexpr std::uint64_t kCombineNoticeUs = 1'500'000; // how long a combination's result shows

// Everything the radial menu's look depends on, packed so a change of any part changes the key (never 0).
std::uint64_t radial_overlay_key(std::uint64_t now) {
    const auto chosen = g_radial_wheel.chosen();
    const auto open_step = static_cast<std::uint64_t>(g_radial_wheel.open_progress(now) * 4.0f); // 0..4
    return 1u | (std::uint64_t{g_radial_wheel.visible()} << 1u) | (std::uint64_t{g_radial_wheel.set() & 7u} << 2u) |
           (std::uint64_t{chosen ? *chosen + 1u : 0u} << 5u) | (open_step << 9u) |
           (std::uint64_t{g_gathering.radial_version()} << 12u);
}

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
std::atomic<int> g_rumble_level{2}; // --rumble 0..3: 0=Off, 1=Low, 2=Medium, 3=High
#if defined(MHF_HAS_FRONTEND)
std::atomic<mhf::psp::Frontend *> g_haptics_frontend{nullptr};
struct HapticsFrontendScope {
    explicit HapticsFrontendScope(mhf::psp::Frontend &fe) noexcept {
        g_haptics_frontend.store(&fe, std::memory_order_release);
    }
    ~HapticsFrontendScope() noexcept {
        g_haptics_frontend.store(nullptr, std::memory_order_release);
    }
    HapticsFrontendScope(const HapticsFrontendScope &) = delete;
    HapticsFrontendScope &operator=(const HapticsFrontendScope &) = delete;
};
#endif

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
#if defined(MHF_HAS_FRONTEND)
                if (auto *fe = g_haptics_frontend.load(std::memory_order_acquire)) {
                    const float norm = std::clamp(static_cast<float>(dmg) / 80.0f, 0.18f, 1.0f);
                    if (chit.heavy_crit) {
                        fe->trigger_haptic(0.55f + 0.45f * norm, 0.60f + 0.40f * norm, 0.20f, 0.55f + 0.35f * norm, 165u);
                    } else {
                        fe->trigger_haptic(0.22f + 0.35f * norm, 0.35f + 0.45f * norm, 0.0f, 0.20f + 0.25f * norm, 95u);
                    }
                }
#endif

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
    if constexpr (region::mh_lobby_refresh_equip.has_value()) {
        if (g_item_loadouts.take_equip_refresh_pending()) {
            Context c = ctx;
            rt.call(c, *region::mh_lobby_refresh_equip);
        }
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
#if defined(MHF_HAS_FRONTEND)
constexpr std::uint32_t kRenderCameraViewOffset = 2944;
constexpr std::uint32_t kRenderPlayerAreaOffset = 0x29Au;
constexpr std::uint16_t kNoPlayerArea = 0xFFFFu;
mhf::psp::Frontend *g_render_camera_frontend{};
mhf::psp::RenderCameraInput g_render_camera_inputs{};
std::uint64_t g_camera_steered_flip = 0; // the update in which the camera last had the pad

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
    inputs.steered = g_camera_steered_flip == flip;
    inputs.area = g_monster_tracker.player_area();
    if (!g_monster_tracker.in_active_quest()) {
        const auto player = local_player(memory);
        inputs.area = player && memory.contains(player + kRenderPlayerAreaOffset, 2u)
                          ? memory.load16(player + kRenderPlayerAreaOffset) : std::uint16_t{0};
        // The training school menu has a camera but no hunter in an area: such rooms count as one area of their own.
        if (!inputs.area) inputs.area = kNoPlayerArea;
    }
    if (!inputs.area) return;
    static const bool trace_menu = mhf::psp::trace_enabled("menu");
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

float g_swamp_whitening = 0.0f;
std::uint16_t g_swamp_whitening_area = 0u;
std::uint64_t g_swamp_whitening_sample_us = 0;

void on_swamp_effect13_update(Runtime &rt, Context &ctx) {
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

std::uint32_t g_stage_effect_mode = 0u;
std::uint32_t g_stage_flash_word = 0u;
std::int8_t g_stage_quest_night = -1;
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
    // The active quest's time of day: quest record byte 0x67 (0 = day, 1 = night; 0x66 is the map). The record
    // starts 4 bytes before its "2NDG" magic, as guild_scaling.cpp reads it.
    g_stage_quest_night = -1;
    if constexpr (region::mh_quest_manager) {
        const std::uint32_t qm_ptr = *region::mh_quest_manager;
        const std::uint32_t qm = memory.contains(qm_ptr, 4u) ? memory.load32(qm_ptr) : 0u;
        const std::uint32_t header = (qm != 0u && memory.contains(qm + 0x4Cu, 4u)) ? memory.load32(qm + 0x4Cu) : 0u;
        if (header != 0u && (header & 3u) == 0u && memory.contains(header, 0x68u) &&
            memory.load32(header + 4u) == 0x47444E32u) {
            g_stage_quest_night = memory.load8(header + 0x67u) != 0u ? 1 : 0;
        }
    }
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

void sample_mist_ground(Runtime &rt, const Context &ctx) {
    g_mist_ground.reset();
    const auto area = g_monster_tracker.player_area();
    if (!g_monster_tracker.in_active_quest() || area == 0) {
        g_area_height_cache.clear();
        return;
    }

    auto &memory = rt.memory();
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
    if (!std::isfinite(ground) || std::fabs(ground - point[1]) > 120.0f) return;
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
                    g_area_height_cache.heights[idx] = mhf::psp::GroundHeightField::kVoidHeight;
                    g_area_height_cache.state[idx] = 2u;
                    dirty = true;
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
            pose.quest_night = g_stage_quest_night;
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
            static std::uint16_t s_prev_area = 0xFFFFu;
            static std::uint32_t s_prev_btns = 0u;
            static std::uint64_t s_roll_until_us = 0u;
            static std::uint64_t s_attack_impact_us = 0u;
            static std::uint64_t s_last_attack_us = 0u;
            const std::uint32_t btns = mhf::psp::controller_state(rt).buttons;
            if (pose.ground_area != s_prev_area) {
                s_prev_area = pose.ground_area;
                s_prev_btns = btns;
                s_roll_until_us = 0u;
                s_attack_impact_us = 0u;
                s_last_attack_us = 0u;
            }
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
        pose.gathering_cue_level = g_gathering.cue_level;
        pose.mining_glow = mining_glow(pose.ground_area);
        if (g_gathering.cue_area() == pose.ground_area) {
            for (const auto &spot : g_gathering.cue_spots()) {
                if (pose.gathering_spot_count == pose.gathering_spots.size()) break;
                const auto &[x, y, z] = spot.position;
                auto &shown = pose.gathering_spots[pose.gathering_spot_count++];
                shown = {x, y, z, spot.bugs, {}};
                if (!spot.bugs) shown.crack = mhf::mhfu::mining_crack(x, z);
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
        // Read-only rising-edge check on Player::hit_received (0x285) for heavy taking-damage rumble.
        static bool s_player_hit_prev = false;
        constexpr std::uint32_t kPlayerHitReceived = 0x285u;
        const std::uint32_t player = g_monster_tracker.player_address();
        if (player != 0u && rt.memory().contains(player + kPlayerHitReceived, 1u)) {
            const bool hit_now = rt.memory().load8(player + kPlayerHitReceived) != 0u;
            if (hit_now && !s_player_hit_prev) {
                frontend.trigger_haptic(0.85f, 0.35f, 0.70f, 0.25f, 220u);
            }
            s_player_hit_prev = hit_now;
        } else {
            s_player_hit_prev = false;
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
        if (g_aspects_put.size() >= 32u) g_aspects_put.erase(g_aspects_put.begin());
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
    if (ctx.gpr[kRegA0] == 1u) g_camera_steered_flip = mhf::psp::display_state(rt).frames + 1u;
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
    float x = g_radial_steering ? 0.0f : mhf::psp::controller_state(rt).right_stick_x;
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
    float y = g_radial_steering ? 0.0f : mhf::psp::controller_state(rt).right_stick_y;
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
    // A crash writes what went wrong where the launcher's report looks (MHF_CRASH_DIR), else next to the log.
    mhf::crash::install(argc > 0 ? std::filesystem::path(argv[0]).stem().string() : "mhfu", "crashes");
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
    int target_fps = 1; // --fps auto|N: Auto (1, a cap just under a VRR refresh), 0 = Off (uncapped), or a 30..360 fps cap
    int frame_gen = -2;  // --frame-gen M: 0 = Off, 2..4 = x2..x4 (-2 = the saved setting)
    int hud_size = 100; // --hud-size N: the quest HUD's size in percent (enhancement)
    mhf::psp::PerfOverlaySettings perf; // --perf-overlay*: Frontend::set_perf_overlay
    bool perf_given = false;            // none given: the saved setting
    bool widescreen = false; // --widescreen: the 3D fills a window wider than the PSP's screen (enhancement)
    // The projected shadows (enhancement): --projected-shadows turns them on, --no-whole-map-shadows leaves only the hunter and
    // monsters casting, --shadow-quality 0..2 (low by default), --shadow-darkness 0..100 (50: as each zone was tuned).
    bool projected_shadows = false, whole_map_shadows = true, enhanced_lighting = false;
    std::uint32_t vulkan_effects_mask = mhf::psp::kVkEffectDefault;
    int upscaler = 0, fsr_quality = 2;
    bool dynamic_res = false;
    int dynamic_res_min = 70;
    int aa_mode = 1; // 0=Off, 1=FXAA, 2=SMAA (3, formerly TAA, also selects SMAA)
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
    std::string menu_key{"Escape"};    // --menu-key: keyboard code that opens the in-game menu
    std::string menu_pad{"start+back"}; // --menu-pad: controller button/combo that opens the in-game menu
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
        else if (a == "--dump-every" && i + 1 < argc) dump_every = std::max(1u, static_cast<unsigned>(std::stoul(argv[++i])));
        else if (a == "--dump-from" && i + 1 < argc) dump_from = std::stod(argv[++i]);
        else if (a == "--seconds" && i + 1 < argc) seconds = std::stod(argv[++i]);
        else if (a == "--window") window = true;
        else if (a == "--software") { software = true; backend_name = "software"; }
        else if (a == "--vulkan") { software = false; backend_name = "vulkan"; }
        else if (a == "--backend" && i + 1 < argc) {
            backend_name = argv[++i];
            software = (backend_name == "software" || backend_name == "sw");
        }
        else if (a == "--scale" && i + 1 < argc) render_scale = std::clamp(std::stoi(argv[++i]), 1, 11);
        else if (a == "--fullscreen") fullscreen = true;
        else if (a == "--smooth-textures") smooth_textures = true; // enhancement, off by default
        else if (a == "--fps" && i + 1 < argc) {
            const std::string_view value = argv[++i];
            const int v = value == "auto" ? 1 : std::stoi(std::string(value));
            target_fps = v == 1 ? 1 : (v <= 0) ? 0 : std::clamp(v, 30, 360);
        }
        else if (a == "--frame-gen" && i + 1 < argc) {
            const int v = std::stoi(argv[++i]);
            frame_gen = v <= 0 ? 0 : std::min(v, 4); // 1 = Auto
        }
        else if (a.starts_with("--perf-overlay") && i + 1 < argc) { // set_perf_overlay clamps them
            const int v = std::stoi(argv[++i]);
            perf_given = true;
            if (a == "--perf-overlay") perf.corner = v;
            else if (a == "--perf-overlay-level") perf.level = v;
            else if (a == "--perf-overlay-kernel-metrics") perf.kernel_metrics = v != 0;
            else if (a == "--perf-overlay-size") perf.size = v;
            else if (a == "--perf-overlay-saturation") perf.saturation = v;
            else if (a == "--perf-overlay-opacity") perf.opacity = v;
        }
        else if (a == "--hud-size" && i + 1 < argc) hud_size = std::clamp(std::stoi(argv[++i]), 50, 100); // enhancement
        else if (a == "--widescreen") widescreen = true; // enhancement, off by default
        else if (a == "--projected-shadows") projected_shadows = true; // enhancement, off by default
        else if (a == "--enhanced-lighting") enhanced_lighting = true;
        else if (a == "--no-enhanced-lighting") enhanced_lighting = false;
        else if (a == "--vulkan-effects-mask" && i + 1 < argc)
            vulkan_effects_mask = mhf::psp::settle_vk_mask(static_cast<std::uint32_t>(std::stoul(argv[++i], nullptr, 0)));
        else if (a == "--upscaler" && i + 1 < argc) // 0 off, 2 FSR4 (an older 1, 3 or 4: FSR4)
            upscaler = std::stoi(argv[++i]) != 0 ? 2 : 0;
        else if (a == "--fsr-mode" && i + 1 < argc) // (before --upscaler: 0 off, else FSR4)
            upscaler = std::stoi(argv[++i]) != 0 ? 2 : 0;
        else if (a == "--fsr-quality" && i + 1 < argc)
            fsr_quality = std::clamp(std::stoi(argv[++i]), 0, 5);
        else if (a == "--dynamic-res")
            dynamic_res = true;
        else if (a == "--no-dynamic-res")
            dynamic_res = false;
        else if (a == "--dynamic-res-min" && i + 1 < argc)
            dynamic_res_min = std::clamp(std::stoi(argv[++i]), 50, 90);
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
        else if (a == "--smithy-trees") g_smithy_trees = true; // enhancement, off by default
        else if (a == "--analog-camera") analog_camera = true; // enhancement, off by default
        else if (a == "--analog-camera-turn-speed" && i + 1 < argc)
            g_turn_speed = static_cast<float>(std::clamp(std::stoi(argv[++i]), 50, 200)) / 100.0f; // in percent
        else if (a == "--analog-camera-tilt-speed" && i + 1 < argc)
            g_tilt_speed = static_cast<float>(std::clamp(std::stoi(argv[++i]), 50, 200)) / 100.0f; // in percent
        else if (a == "--mouse-camera") g_mouse_camera = true; // enhancement, off by default; works with --analog-camera
        else if (a == "--mouse-camera-speed" && i + 1 < argc)
            g_mouse_speed = static_cast<float>(std::clamp(std::stoi(argv[++i]), 25, 300)) / 100.0f; // in percent
        else if (a == "--rumble" && i + 1 < argc)
            g_rumble_level.store(std::clamp(std::stoi(argv[++i]), 0, 3), std::memory_order_relaxed);
        else if (a == "--gathering-cues" && i + 1 < argc)
            g_gathering.cue_level = std::clamp(std::stoi(argv[++i]), 0, 2);
        else if (a == "--gathering-indicators") g_gathering.indicators = true;
        else if (a == "--auto-gathering-tools") g_gathering.automatic_tools = true;
        else if (a == "--infinite-gathering-tools") g_gathering.infinite_tools = true;
        else if (a == "--quest-box-icons") g_gathering.quest_box_icons = true;
        else if (a == "--modern-carving") g_gathering.modern_carving = true;
        else if (a == "--invulnerable-carve-quest") g_invulnerable_carve_quest = true; // enhancement, off by default
        else if (a == "--backward-roll") g_backward_roll = true; // enhancement, off by default
        else if (a == "--skip-quest-clear-timer") g_skip_quest_clear_timer = true;
        else if (a == "--item-pouch-loadouts") g_item_pouch_loadouts = true;
        else if (a == "--capturable-indicator") g_capturable_indicator = true;
        else if (a == "--quest-start-tracker") g_quest_start_tracker = true;
        else if (a == "--infinite-whetstone") g_infinite_whetstone = true;
        else if (a == "--damage-numbers") g_damage_numbers_enabled = true;
        else if (a == "--no-radial-menu") g_radial_menu = false;
        else if (a == "--combo-books-from-box") g_combo_books_from_box = true;
        else if (a == "--infinite-paintballs") g_infinite_paintballs = true;
        else if (a == "--better-sharpness") better_sharpness = true;
        else if (a == "--key-quest-markers") g_key_quest_markers = true; // enhancement
        else if (a == "--horn-songs") horn_songs = true; // enhancement
        else if (a == "--horn-songs-place" && i + 1 < argc) horn_songs_place = argv[++i];
        else if (a == "--guild-quest-scaling") guild_quest_scaling = true; // enhancement, off by default
        else if (a == "--music-volume" && i + 1 < argc) options.music_volume = std::max(0.0, std::min(100.0, std::stod(argv[++i])));
        else if (a == "--sfx-volume" && i + 1 < argc) options.sfx_volume = std::max(0.0, std::min(100.0, std::stod(argv[++i])));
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
        else if (a == "--menu-key" && i + 1 < argc) menu_key = argv[++i];
        else if (a == "--menu-pad" && i + 1 < argc) menu_pad = argv[++i];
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
            frame_gen = 0;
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
    options.adhoc_product_code = product_code; // also offline: the menu can choose a server mid-game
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
                    g_smithy_tree.set_icons(*loadout_icons);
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
            runtime.register_hook("mh_stage_flash_draw", &on_stage_fog_draw);
        }
        runtime.register_hook("mh_draw_wait", &on_draw_wait); // sleeps through the game's wait for its drawing
        if (smithy_layout) smithy_browse = true; // the layout scrolls the list with Info open
        if (kSmithyBrowseMapped) { // the weapon tree can be switched on while playing, so the hooks are always on
            runtime.register_hook("mh_smithy_create_list_update", &on_smithy_create_list_update);
            runtime.register_hook("mh_smithy_improve_list_update", &on_smithy_improve_list_update);
            runtime.register_hook("mh_smithy_model_update", &on_smithy_model_update);
            runtime.register_hook("mh_smithy_menu_update", &on_smithy_menu_update);
        }
        if (smithy_browse && kSmithyBrowseMapped) {
            for (const char *patch : kSmithyBrowsePatches) runtime.enable_patch(patch);
            g_smithy_browse = true;
            if (smithy_layout && kSmithyLayoutMapped) {
                for (const char *patch : kSmithyLayoutPatches) runtime.enable_patch(patch);
                runtime.register_hook("mh_smithy_panel_draw", &on_smithy_panel_draw);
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
        runtime.register_hook("mh_post_attack_roll_angle", &on_post_attack_roll_angle);
        if (const std::filesystem::path dir = !controls_file.empty() ? std::filesystem::path(controls_file).parent_path()
                                                                      : std::filesystem::path(options.memstick_root);
            !controls_file.empty() || !options.memstick_root.empty()) {
            const std::string loadouts = (dir / "item_loadouts.txt").string();
            g_item_loadouts.set_storage_path(loadouts);
            g_smithy_tree.set_wishlist_path(loadouts + ".wishlist");
        }
        if (auto text_arc = mhf::mhfu::load_game_text_archive(options.disc_image, exe); !text_arc.empty()) {
            g_item_loadouts.set_text_archive(std::move(text_arc));
            g_smithy_tree.set_text_archive(&g_item_loadouts.text_archive());
        }
        g_item_loadouts.set_wishlist_live({
            [](const psprecomp::GuestMemory &memory) { return g_smithy_tree.wishlist_view(memory); },
            [](const mhf::mhfu::Wish &wish) { g_smithy_tree.remove_wish(wish); },
        });
        g_item_loadouts.set_radial_live({
            [](std::uint16_t id) { return g_gathering.pouch_count(id); },
            [](std::size_t recipe) { return g_gathering.combine_rate(recipe); },
            [rt = &runtime]() -> const std::vector<mhf::mhfu::CombineRecipe> & {
                return g_gathering.ensure_combine_recipes(rt->memory());
            },
            [](std::uint64_t now) {
                const auto &o = g_gathering.combine_outcome();
                return o.at_us != 0u && now - o.at_us < kCombineNoticeUs ? std::pair{o.result, o.made}
                                                                         : std::pair<std::uint16_t, bool>{};
            }});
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
        if (true_weapon_values || (window && kTrueWeaponValuesMapped)) {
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
        HapticsFrontendScope haptics_scope{frontend};
        struct FrontendGlobalsScope {
            ~FrontendGlobalsScope() noexcept {
                g_sharpness_frontend = nullptr;
                g_render_camera_frontend = nullptr;
                g_gathering.input_blocked = {};
            }
        } frontend_globals_scope;
        frontend.set_rumble_level(g_rumble_level.load(std::memory_order_relaxed));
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
            frontend.set_menu_bindings(menu_key, menu_pad);
            frontend.set_friends_files(friends_file, friend_actions_file);
            if (!texture_pack.empty()) frontend.set_texture_pack(texture_pack, product_code, pack_mipmaps, anisotropy);
            frontend.set_shadow_cave_zones({std::begin(kShadowCaveZones), std::end(kShadowCaveZones)});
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
            frontend.set_upscaler(upscaler, fsr_quality);
            frontend.set_dynamic_res(dynamic_res, dynamic_res_min);
            if (frame_gen != -2) frontend.set_frame_gen(frame_gen);
            if (perf_given) frontend.set_perf_overlay(perf);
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
                     poll_at = std::uint64_t{0}, radial_r3 = false, radial_stick_latch = false,
                     previous = std::move(extra)]() mutable {
                const std::uint64_t now = rt->now_us();
                if (now - poll_at >= 8'000u) {
                    poll_at = now;
                    const auto &pad = mhf::psp::controller_state(*rt);
                    // The host pad before the overrides below: L is kept from the game while the wheel is up, and the
                    // whole pad while the loadout panel is.
                    const auto raw = frontend.game_input_blocked() ? mhf::psp::ControllerState{} : frontend.raw_controller();
                    const bool in_quest_ovl = quest_overlay_at(*rt, region::mh_horn_songs.value_or(0));
                    // The local player also exists in Pokke and during quest setup.
                    // Stage 255 is Great Forest 8 in quests, but a sentinel during boot.
                    const auto player = local_player(rt->memory());
                    std::uint16_t stage = 0;
                    if (player && rt->memory().contains(player + kRenderPlayerAreaOffset, 2u)) {
                        stage = rt->memory().load16(player + kRenderPlayerAreaOffset);
                        if (!in_quest_ovl && !is_pokke_stage(stage)) stage = 0;
                    }
                    frontend.set_lighting_location(stage, stage_lighting_zone(stage));
                    // Live read-only Pokke Kitchen cooking menu reader (stage 13, dialog 39, flag 1).
                    // Live struct verified in ULJM05500-FUC at 0x09CF679C..0x09CF67FC:
                    //   +0x00 open (u32), +0x04 step (0=Meal A, 1=Meal B, 2=confirm, 3=cooking),
                    //   +0x08 ing1_id, +0x0C ing2_id, +0x14 chef_tier (0..4 => 1..5 chefs),
                    //   +0x18 cursor (0..15), +0x20 slots[16] (Today's Meals IDs).
                    if constexpr (kFucomplete) {
                        if (stage == 13u && !in_quest_ovl) {
                            // ponytail: FUComplete-only live overlay addresses; move to symbols.toml on next codegen pass.
                            constexpr std::uint32_t kDialogState = 0x09B0AC38u;
                            constexpr std::uint32_t kDialogFlag = 0x09B0AC40u;
                            constexpr std::uint32_t kKitchenBase = 0x09CF679Cu;
                            const auto &pm = rt->memory();
                            if (pm.contains(kDialogState, 1u) && pm.contains(kDialogFlag, 1u) &&
                                pm.load8(kDialogState) == 39u && pm.load8(kDialogFlag) == 1u &&
                                pm.contains(kKitchenBase, 0x60u)) {
                                const std::uint32_t k_open = pm.load32(kKitchenBase + 0x00u);
                                const std::uint32_t step = pm.load32(kKitchenBase + 0x04u);
                                const std::uint32_t ing1_raw = pm.load32(kKitchenBase + 0x08u);
                                const std::uint32_t ing2_raw = pm.load32(kKitchenBase + 0x0Cu);
                                const std::uint32_t chef_tier = pm.load32(kKitchenBase + 0x14u);
                                const std::uint32_t cursor = pm.load32(kKitchenBase + 0x18u);
                                const std::uint8_t chefs =
                                    static_cast<std::uint8_t>(chef_tier >= 4u ? 5u : chef_tier + 1u);
                                const std::uint32_t hover_id =
                                    (cursor < 16u) ? pm.load32(kKitchenBase + 0x20u + cursor * 4u) : 0xFFFFFFFFu;
                                const std::uint32_t id1 = (step == 0u) ? hover_id : ing1_raw;
                                const bool has2 = (step >= 1u);
                                const std::uint32_t id2 = (step == 1u) ? hover_id : ing2_raw;

                                // step 0 = Meal A, step 1 = Meal B, step 2 = Yes/No confirm, step 3 = cooking starts.
                                const bool menu_ready = (k_open == 1u) && (step <= 2u) && (chef_tier <= 4u) &&
                                                        (step >= 1u || ing2_raw == 0xFFFFFFFFu);
                                if (menu_ready) {
                                    const auto g1 = mhf::mhfu::food_group_for_ingredient(chefs, id1);
                                    const auto g2 = has2 ? mhf::mhfu::food_group_for_ingredient(chefs, id2)
                                                         : mhf::mhfu::FoodGroup::Meat;
                                    const bool was_active = g_kitchen_effects.active;
                                    g_kitchen_effects.mark_open(now, chefs, g1, g2, has2);
                                    // Refresh live Felyne Chef skills once per menu open (GameSys + 0x69703 + slot * 0x70).
                                    if (!was_active || !g_kitchen_effects.skills_loaded) {
                                        g_kitchen_effects.skills.clear();
                                        g_kitchen_effects.skills_loaded = true;
                                        if (region::mh_game_sys && pm.contains(*region::mh_game_sys, 4u)) {
                                            const std::uint32_t gs = pm.load32(*region::mh_game_sys);
                                            constexpr std::uint32_t kChefSkillBase = 0x69703u;
                                            constexpr std::uint32_t kChefStride = 0x70u;
                                            if (gs != 0u) {
                                                for (std::uint32_t slot = 0u; slot < chefs; ++slot) {
                                                    const std::uint32_t addr = gs + kChefSkillBase + slot * kChefStride;
                                                    if (!pm.contains(addr, 3u)) continue;
                                                    for (std::uint32_t k = 0u; k < 3u; ++k) {
                                                        std::string name = mhf::mhfu::felyne_skill_name(pm.load8(addr + k));
                                                        if (name.empty()) continue;
                                                        if (std::find(g_kitchen_effects.skills.begin(),
                                                                      g_kitchen_effects.skills.end(),
                                                                      name) == g_kitchen_effects.skills.end()) {
                                                            g_kitchen_effects.skills.push_back(std::move(name));
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                } else {
                                    g_kitchen_effects.clear();
                                }
                            } else {
                                g_kitchen_effects.clear();
                            }
                        } else if (g_kitchen_effects.active) {
                            g_kitchen_effects.clear();
                        }
                    }
                    if (in_quest_ovl) {
                        g_quest_timer_skip.poll(rt->memory(), pad.buttons, now,
                                                g_skip_quest_clear_timer.load(std::memory_order_relaxed));
                        g_infinite_consumables.poll(rt->memory(),
                                                    g_infinite_whetstone.load(std::memory_order_relaxed),
                                                    g_infinite_paintballs.load(std::memory_order_relaxed));
                        g_monster_tracker.poll(rt->memory(),
                                               g_quest_start_tracker.load(std::memory_order_relaxed),
                                               g_capturable_indicator.load(std::memory_order_relaxed));
                        if (g_smithy_trees.load(std::memory_order_relaxed)) {
                            g_smithy_tree.watch_wishes(rt->memory(), mhf::mhfu::SmithyTree::WishWatch::kQuest, now);
                        }
                        // The radial menu. While it is up the d-pad (the right stick's camera presses among it) is
                        // kept from the game; L itself still reaches it, so L with Square or Circle works as ever.
                        using namespace mhf::psp::buttons;
                        const auto &sets = g_item_loadouts.radial_sets();
                        mhf::mhfu::RadialWheel::Input wheel_in;
                        // Empty sets open too, so the menu shows where to fill them instead of doing nothing.
                        // Once up it stays over the game's own L menu, which pauses the updates radial_ready needs.
                        wheel_in.allowed = g_radial_menu.load(std::memory_order_relaxed) &&
                                           (g_radial_wheel.visible() ? g_gathering.radial_stays_open()
                                                                     : g_gathering.radial_ready(now));
                        wheel_in.l_held = (raw.buttons & kLTrigger) != 0u;
                        wheel_in.face_held = (raw.buttons & (kCross | kCircle | kSquare | kTriangle)) != 0u;
                        wheel_in.r3_pressed = raw.right_stick_click && !radial_r3;
                        wheel_in.x = raw.right_stick_x;
                        wheel_in.y = raw.right_stick_y;
                        wheel_in.now_us = now;
                        radial_r3 = raw.right_stick_click;
                        const bool was_up = g_radial_wheel.visible();
                        const auto use = g_radial_wheel.step(wheel_in);
                        if (static const bool trace = mhf::psp::trace_enabled("actions"); trace && was_up && !g_radial_wheel.visible())
                            std::fprintf(stderr, "[mhfu][actions] t=%llu radial closed allowed=%d l_held=%d used=%d\n",
                                         static_cast<unsigned long long>(now / 1000u), wheel_in.allowed ? 1 : 0,
                                         wheel_in.l_held ? 1 : 0, use ? 1 : 0);
                        if (!wheel_in.allowed) {
                            g_gathering.radial_item = g_gathering.radial_combine = 0;
                            g_gathering.radial_gesture = 0;
                        } else if (use) {
                            using mhf::mhfu::RadialKind;
                            const auto &slot = sets[g_radial_wheel.set()][*use];
                            if (slot.kind == RadialKind::item || slot.kind == RadialKind::ammo) g_gathering.radial_item = slot.id;
                            else if (slot.kind == RadialKind::combine)
                                g_gathering.radial_combine = static_cast<std::uint16_t>(slot.id + 1u);
                            else if (slot.kind == RadialKind::gesture)
                                g_gathering.radial_gesture = static_cast<std::uint8_t>(slot.id);
                        }
                        if (g_radial_wheel.visible()) {
                            radial_stick_latch = true;
                        } else if (radial_stick_latch &&
                                   std::hypot(raw.right_stick_x, raw.right_stick_y) < mhf::mhfu::RadialWheel::kCentre) {
                            radial_stick_latch = false;
                        }
                        g_gathering.radial_open = g_radial_wheel.visible();
                        g_gathering.radial_combine_set =
                            mhf::mhfu::radial_kind_of_set(g_radial_wheel.set()) == mhf::mhfu::RadialKind::combine;
                        g_radial_steering = g_radial_wheel.visible() || radial_stick_latch;
                        frontend.set_game_input_suppressed(false);
                        // L stays with the game: its item bar is up beside the wheel and L with Square or Circle
                        // still turns it, as in later games.
                        frontend.set_game_button_overrides(g_radial_steering ? kUp | kDown | kLeft | kRight : 0u, 0u);
                        frontend.set_game_text_input(false);
                    } else {
                        if (kSmithyBrowseMapped && g_smithy_trees.load(std::memory_order_relaxed)) {
                            using Watch = mhf::mhfu::SmithyTree::WishWatch;
                            const bool town = village_overlay_at(*rt, region::mh_smithy_create_info_setup.value_or(0));
                            g_smithy_tree.watch_wishes(rt->memory(), town ? Watch::kTown : Watch::kElsewhere, now);
                        }
                        g_radial_wheel.step({});
                        g_gathering.radial_open = g_gathering.radial_combine_set = g_radial_steering = radial_stick_latch = false;
                        // A pick still waiting for an update when the quest ended is dropped, not used in the next one.
                        g_gathering.radial_item = g_gathering.radial_combine = 0;
                        g_gathering.radial_gesture = 0;
                        g_quest_timer_skip.clear();
                        g_infinite_consumables.clear(&rt->memory());
                        g_monster_tracker.clear();
                        g_damage_numbers.clear();
                        g_item_loadouts.poll_box_ui(rt->memory(), raw.buttons, now,
                                                    g_item_pouch_loadouts.load(std::memory_order_relaxed),
                                                    box_stick(raw));
                        if (g_item_loadouts.renaming()) {
                            using G = mhf::psp::Frontend::GameTextEvent::Kind;
                            for (const auto &ev : frontend.take_game_key_events()) {
                                if (ev.kind == G::Text) g_item_loadouts.handle_text_input(ev.text);
                                else if (ev.kind == G::Backspace) g_item_loadouts.handle_text_backspace();
                                else if (ev.kind == G::Enter) g_item_loadouts.handle_text_confirm(now);
                                else if (ev.kind == G::Escape) g_item_loadouts.handle_text_cancel();
                            }
                        }
                        g_smithy_tree.poll(rt->memory(), raw, now, g_smithy_trees.load(std::memory_order_relaxed));
                        frontend.set_game_input_suppressed(g_item_loadouts.suppress_game_input() ||
                                                           g_smithy_tree.suppress_game_input());
                        frontend.set_game_button_overrides(
                            g_item_loadouts.game_button_clear_mask() | g_smithy_tree.game_button_clear_mask(),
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
                extra = [&frontend, &runtime, last_frame = std::uint64_t{0},
                         shown = std::optional<mhf::mhfu::Sharpness>{}, previous = std::move(extra)]() mutable {
                    if (previous) previous();
                    if (!g_better_sharpness) {
                        if (shown) frontend.set_hud_bar(std::nullopt);
                        shown.reset();
                        last_frame = 0;
                        return;
                    }
                    // SetFrameBuf counts game frames. Native frames between them reuse the last painted bar.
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
            frontend.add_game_option({"damageNumbers", "Floating damage numbers",
                                      "Shows World/Rise/Wilds-style floating damage numbers when hitting monsters.",
                                      false, g_damage_numbers_enabled.load() ? 1 : 0, 0, 1, 1, "",
                                      [](int v) {
                                          g_damage_numbers_enabled = v != 0;
                                          if (v == 0) g_damage_numbers.clear();
                                      }, "Combat & HUD"});
            frontend.add_game_option({"radialMenu", "Radial item menu",
                                      "Hold L in a quest for a wheel of items: point with the right stick, let go of L "
                                      "to use, R3 for the next set. Set it up at the item box (Loadouts, Radial tab).",
                                      false, g_radial_menu.load() ? 1 : 0, 0, 1, 1, "",
                                      [](int v) { g_radial_menu = v != 0; }, "Combat & HUD"});
            frontend.add_game_option({"capturableIndicator", "Capturable monster indicator",
                                      "Turns a capturable large monster's minimap dot cyan instead of pink.",
                                      false, g_capturable_indicator.load() ? 1 : 0, 0, 1, 1, "",
                                      [](int v) { g_capturable_indicator = v != 0; }, "Combat & HUD"});
            frontend.add_game_option({"questStartTracker", "Quest-start monster tracker (60s)",
                                      "Reveals large monsters on the map for the first minute of each quest.",
                                      false, g_quest_start_tracker.load() ? 1 : 0, 0, 1, 1, "",
                                      [](int v) { g_quest_start_tracker = v != 0; }, "Combat & HUD"});
            if (region::mh_gathering_probe && region::mh_gathering_interact) {
                frontend.add_game_option({"gatheringAssistance", "Gathering assistance",
                    "Shows nearby targets; Circle selects a usable pickaxe, bug net, or bait.",
                    false, g_gathering.indicators && g_gathering.automatic_tools ? 1 : 0, 0, 1, 1, "",
                    [&load_gathering_icons](int v) {
                        if (v != 0) load_gathering_icons();
                        g_gathering.indicators = g_gathering.automatic_tools = v != 0;
                    }, "Gathering & Carving"});
                if constexpr (kFucomplete) { // the only release whose world camera the renderer knows
                    if (!software) {
                        frontend.add_game_option({"gatheringCues", "Gathering spot cues",
                            "A glow in mining cracks and insects over bug spots until used up.",
                            false, g_gathering.cue_level, 0, 2, 1, "",
                            [](int v) { g_gathering.cue_level = v; }, "Gathering & Carving", {"Off", "Subtle", "Clear"}});
                    }
                }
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
            frontend.add_game_option({"backwardRoll", "Backward post-attack roll",
                "Allows rolling backward out of attacks instead of snapping to a side roll. Lance, Gunlance, and Bow hops are unchanged.",
                false, g_backward_roll.load() ? 1 : 0, 0, 1, 1, "",
                [](int v) { g_backward_roll = v != 0; }, "Camera"});
            auto qol_painter = std::make_shared<mhf::overlay::Painter>(std::filesystem::path(argv[0]).parent_path() / "fonts");
            extra = [&frontend, rt = &runtime, qol_painter, previous = std::move(extra),
                     shown = std::optional<mhf::mhfu::QuestMarker>{},
                     image = std::shared_ptr<const std::vector<std::uint32_t>>{},
                     qol_pool = std::array<std::shared_ptr<std::vector<std::uint32_t>>, 2>{},
                     qol_overlay_active = false,
                     hud_drawn_at = std::uint64_t{0}, radial_drawn = std::uint64_t{0},
                     box_drawn = std::uint64_t{0}]() mutable {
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
                            using enum mhf::mhfu::MonsterSpecies;
                            switch (m.species_id) {
                            case Lunastra:
                            case Teostra:
                                rgb[0] = 1.00f; rgb[1] = 0.38f; rgb[2] = 0.08f; rad = 460.0f; inten = 0.95f * pulse; break;
                            case Kirin:
                            case Khezu:
                            case RedKhezu:
                                rgb[0] = 0.35f; rgb[1] = 0.78f; rgb[2] = 1.00f; rad = 440.0f; inten = 0.90f * pulse; break;
                            case Fatalis:
                            case CrimsonFatalis:
                            case Akantor:
                                rgb[0] = 1.00f; rgb[1] = 0.28f; rgb[2] = 0.08f; rad = 520.0f; inten = 0.95f * pulse; break;
                            case WhiteFatalis:
                                rgb[0] = 0.95f; rgb[1] = 0.20f; rgb[2] = 0.32f; rad = 520.0f; inten = 0.95f * pulse; break;
                            case Ukanlos:
                                rgb[0] = 0.50f; rgb[1] = 0.85f; rgb[2] = 1.00f; rad = 480.0f; inten = 0.80f * pulse; break;
                            case Chameleos:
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
                const auto &combined = g_gathering.combine_outcome();
                // The wishlist's notice draws with the radial menu, sharp.
                // Not over the item box or the smithy tree, which draw alone.
                const bool show_wish = g_smithy_tree.wish_notice_up(now) && !g_item_loadouts.box_shown(now) &&
                                       !g_smithy_tree.shown(now);
                const bool show_radial = g_radial_wheel.visible() ||
                                         (combined.at_us != 0u && now - combined.at_us < kCombineNoticeUs) || show_wish;
                if (g_monster_tracker.in_active_quest() || show_skip || show_radial) {
                    const bool show_dmg = g_damage_numbers_enabled.load(std::memory_order_relaxed) && g_damage_numbers.active_count() > 0u;
                    const auto [ow, oh] = frontend.overlay_size();
                    const std::uint64_t size_mix = (static_cast<std::uint64_t>(ow) << 32u) ^ static_cast<std::uint64_t>(oh);
                    if (!show_dmg && !show_skip && !show_radial) {
                        if (qol_overlay_active || image) {
                            qol_overlay_active = false;
                            image.reset();
                            frontend.set_game_overlay(nullptr);
                        }
                    } else if (const std::uint64_t radial_key =
                                   show_radial
                                       ? (radial_overlay_key(now) ^ (std::uint64_t{show_wish} << 63u) ^
                                          (std::uint64_t{show_skip} << 62u) ^ size_mix)
                                       : 0u;
                               show_radial ? (radial_key != radial_drawn || !image || (show_skip && now - hud_drawn_at >= 33'000u))
                                           : now - hud_drawn_at >= 33'000u) {
                        // The radial menu is drawn again only when something on it changes.
                        hud_drawn_at = now;
                        radial_drawn = radial_key;
                        // The radial menu draws sharp, at the window's size; damage numbers wait while it is up.
                        if (show_radial || (show_skip && !show_dmg)) {
                            auto buf = acquire_buf(static_cast<std::size_t>(ow) * static_cast<std::size_t>(oh), false);
                            qol_painter->begin(*buf, ow, oh, static_cast<float>(ow) / 480.0f);
                            if (show_skip) g_quest_timer_skip.render_card(*qol_painter, g_gathering.language);
                            if (show_radial) g_item_loadouts.render_radial_wheel(*qol_painter, rt->memory(), g_radial_wheel, now);
                            if (show_wish) g_smithy_tree.render_wish_notice(*qol_painter);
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
                if (g_item_pouch_loadouts.load(std::memory_order_relaxed) && g_item_loadouts.box_shown(now)) {
                    const auto [ow, oh] = frontend.overlay_size();
                    const std::uint64_t size_mix = (static_cast<std::uint64_t>(ow) << 32u) ^ static_cast<std::uint64_t>(oh);
                    // Only refresh at 500ms while the panel is open; when closed, the static prompt redraws on key/resize only.
                    if (const std::uint64_t box_key = g_item_loadouts.box_ui_key(now) ^ size_mix;
                        box_key != box_drawn || !qol_overlay_active ||
                        (g_item_loadouts.panel_open() && now - hud_drawn_at >= 500'000u)) {
                        hud_drawn_at = now;
                        box_drawn = box_key;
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
                if (g_smithy_tree.shown(now)) {
                    const auto [ow, oh] = frontend.overlay_size();
                    const std::uint64_t size_mix = (static_cast<std::uint64_t>(ow) << 32u) ^ static_cast<std::uint64_t>(oh);
                    // Drawn again only when its look or overlay size changes.
                    if (const std::uint64_t tree_key = g_smithy_tree.ui_key(now) ^ size_mix;
                        tree_key != box_drawn || !qol_overlay_active) {
                        box_drawn = tree_key;
                        auto buf = acquire_buf(static_cast<std::size_t>(ow) * static_cast<std::size_t>(oh), false);
                        qol_painter->begin(*buf, ow, oh, static_cast<float>(ow) / 480.0f);
                        g_smithy_tree.render(*qol_painter, rt->memory(), now);
                        qol_painter->end();
                        image = buf;
                        qol_overlay_active = true;
                        frontend.set_game_overlay(image, ow, oh);
                    }
                    shown.reset();
                    return;
                }
                // Show only after the live menu struct has settled (k_open==1, initialized) + 0.65s materialize delay.
                if (g_kitchen_effects.visible(now, 650000u)) {
                    const auto [ow, oh] = frontend.overlay_size();
                    const std::uint64_t size_mix = (static_cast<std::uint64_t>(ow) << 32u) ^ static_cast<std::uint64_t>(oh);
                    std::uint64_t skills_hash = 0xcbf29ce484222325ull;
                    for (const auto &s : g_kitchen_effects.skills) {
                        for (const unsigned char c : s) skills_hash = (skills_hash ^ c) * 0x100000001b3ull;
                        skills_hash = (skills_hash ^ 0xFFu) * 0x100000001b3ull;
                    }
                    const std::uint64_t kkey =
                        0x4B49544348454E00ull ^ size_mix ^ skills_hash ^
                        (static_cast<std::uint64_t>(g_kitchen_effects.has_ing2 ? 1u : 0u) << 24u) ^
                        (static_cast<std::uint64_t>(g_kitchen_effects.chef_count) << 16u) ^
                        (static_cast<std::uint64_t>(g_kitchen_effects.ing1) << 8u) ^
                        static_cast<std::uint64_t>(g_kitchen_effects.ing2);
                    if (kkey != box_drawn || !qol_overlay_active) {
                        box_drawn = kkey;
                        auto buf = acquire_buf(static_cast<std::size_t>(ow) * static_cast<std::size_t>(oh), false);
                        qol_painter->begin(*buf, ow, oh, static_cast<float>(ow) / 480.0f);
                        mhf::mhfu::draw_meal_effects_panel(*qol_painter, g_kitchen_effects, 480.0f, 272.0f);
                        qol_painter->end();
                        image = buf;
                        qol_overlay_active = true;
                        frontend.set_game_overlay(image, ow, oh);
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
            if (kTrueWeaponValuesMapped) {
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
                                      "Hold Select in your House or Guild Hall Item Box to save and load up to 5 Item & Armor Sets.",
                                      false, g_item_pouch_loadouts.load() ? 1 : 0, 0, 1, 1, "",
                                      [](int v) { g_item_pouch_loadouts = v != 0; }, "Items & Crafting"});
            if (kSmithyBrowseMapped) {
                frontend.add_game_option({"smithyTrees", "Smithy trees (weapons & armor sets)",
                                          "Hold Select on the smithy menus, or press it on a weapon or armor list, for upgrade trees and armor sets with their skills; Circle forges from the tree.",
                                          false, g_smithy_trees.load() ? 1 : 0, 0, 1, 1, "",
                                          [](int v) { g_smithy_trees = v != 0; }, "Items & Crafting"});
            }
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
                                          [rt = &runtime]() {
                                              return village_overlay_at(*rt, region::mh_smithy_create_info_setup.value_or(0)) &&
                                                     g_item_loadouts.can_use_loadouts(rt->memory());
                                          },
                                          [rt = &runtime, selected_slot](int) -> std::string {
                                              return g_item_loadouts.save_preset(rt->memory(), *selected_slot).message;
                                          }});
                frontend.add_game_action({"Load from item box", "Deposits current pouch to box and withdraws the saved preset (Village/Hall only).",
                                          "itemPouchLoadouts", "Item Pouch Loadouts", {}, 0,
                                          [rt = &runtime, selected_slot]() {
                                              return village_overlay_at(*rt, region::mh_smithy_create_info_setup.value_or(0)) &&
                                                     g_item_loadouts.can_use_loadouts(rt->memory()) &&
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
                frontend.add_game_option({"rumble", "Controller rumble",
                                          "Tactile vibration on weapon hits, criticals and taking damage.",
                                          false, g_rumble_level.load(std::memory_order_relaxed), 0, 3, 1, "",
                                          [fe = &frontend](int v) {
                                              g_rumble_level.store(v, std::memory_order_relaxed);
                                              fe->set_rumble_level(v);
                                              if (v > 0) fe->trigger_haptic(0.45f, 0.55f, 0.25f, 0.25f, 110u);
                                          },
                                          "Camera", {"Off", "Low", "Medium", "High"}});
                // The mouse is held in the window while it moves the camera: both switches on.
                frontend.set_mouse_look([] { return g_analog_camera.load() && g_mouse_camera.load(); });
            }
            // Widescreen: the shape the frontend works out from the window reaches the game's camera at every poll.
            extra = [rt = &runtime, fe = &frontend, previous = std::move(extra), last_fog_us = std::uint64_t{0}]() mutable {
                keep_camera_aspect(*rt, fe->game_aspect());
                if constexpr (kFucomplete) {
                    const std::uint64_t now = rt->now_us();
                    if (now - last_fog_us >= 8'000u) {
                        last_fog_us = now;
                        publish_fog_camera(*rt, *fe);
                    }
                }
                if (previous) previous();
            };
            if constexpr (kFucomplete) {
                if (!software && region::mh_render_camera_ptr) {
                    g_render_camera_frontend = &frontend;
                    runtime.register_hook("mh_render_camera_inputs", &capture_render_camera_inputs);
                    runtime.register_hook("mh_render_camera_scene", &publish_render_camera_inputs);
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
