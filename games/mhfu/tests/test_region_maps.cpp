// Tests the region maps in games/mhfu/regions (identification data in the repository, no game data): every map parses,
// every release maps the data entries of --true-weapon-values for each of its languages, a map's per-language format
// entries never share an address (the game program writes only where the loaded language's format is), and every map
// declares every language's names, so the game program builds for every release. Every map also lists the functions
// games/mhfu/tools/prepare.py hooks (mhf_recomp stops when a hooked name is missing) and every instruction patch the
// game program switches on, each one readable.

#include "emitter.hpp"

#include "check.hpp"

#include <toml.hpp>

#include <filesystem>
#include <initializer_list>
#include <set>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
using mhf::psp::recomp::RegionData;
using mhf::psp::recomp::region_data_entries;

std::vector<std::string> element_value_zero_entries(std::initializer_list<const char *> languages) {
    std::vector<std::string> names;
    for (const char *language : languages) {
        names.push_back(std::string("mh_element_value_format_zero_") + language);
        names.push_back(std::string("mh_dual_element_value_zero_") + language);
    }
    return names;
}

RegionData entries_for(const std::string &disc_id) {
    return region_data_entries(fs::path(MHF_MHFU_REGIONS_DIR) / disc_id / "symbols.toml");
}

// The release maps the multipliers and both formats of each of its languages, at different addresses, and declares
// every language's names.
void check_release(const std::string &disc_id, const std::vector<std::string> &own,
                   const std::vector<std::string> &all, bool camera_mapped = true) {
    const RegionData entries = entries_for(disc_id);
    MHF_CHECK(entries.contains("mh_attack_display_multipliers") &&
              entries.at("mh_attack_display_multipliers").has_value());
    std::set<std::uint32_t> addresses;
    for (const auto &name : own) {
        MHF_CHECK(entries.contains(name) && entries.at(name).has_value());
        if (entries.contains(name) && entries.at(name)) addresses.insert(*entries.at(name));
    }
    MHF_CHECK(addresses.size() == own.size());
    for (const auto &name : all) MHF_CHECK(entries.contains(name));
    MHF_CHECK(entries.contains("mh_overlay_region_bases") && entries.at("mh_overlay_region_bases").has_value());

    // Gathering shares host logic across the stock releases and FUComplete.
    for (const char *name : {"mh_gathering_probe", "mh_gathering_interact", "mh_inventory_slot",
                             "mh_gathering_dynamic_nodes", "mh_stage_manager", "mh_stage_gathering_nodes",
                             "mh_gathering_hud_file", "mh_gathering_items_file"}) {
        MHF_CHECK(entries.contains(name));
        if (entries.contains(name)) MHF_CHECK(entries.at(name).has_value());
    }

    for (const char *name : {"mh_sharpness_rows", "mh_sharpness_class_rows", "mh_game_sys", "mh_player_manager",
                             "mh_cockpit", "mh_blademaster_weapons", "mh_weapon_model_classes", "mh_horn_songs"}) {
        MHF_CHECK(entries.contains(name) && entries.at(name).has_value());
    }

    const fs::path map_path = fs::path(MHF_MHFU_REGIONS_DIR) / disc_id / "symbols.toml";
    const auto map = toml::parse_file(map_path.string());
    for (const char *hooked :
         {"mh_overlay_prepare", "mh_supply_box_update", "mh_smithy_create_list_update",
          "mh_smithy_improve_list_update", "mh_smithy_panel_draw", "mh_smithy_model_update", "mh_draw_wait"}) {
        MHF_CHECK(map["functions"][hooked].value<std::uint32_t>().has_value());
    }
    // --smithy-browse and --smithy-layout: their nine patches, all in the village overlay, the two Info functions and
    // the layout tables. --analog-camera: its four call patches, in the camera's d-pad code in the executable (not
    // mapped for every release: then none). Widescreen: its three call patches where a camera is set up and where it
    // makes its culling planes, in every release. --guild-quest-scaling: three call patches in game_task.ovl.
    std::set<std::string> smithy_patches, camera_patches, aspect_patches, gathering_patches, modern_carving_patches,
        carve_invuln_patches, guild_scaling_patches, quest_patches;
    std::set<std::string> sharpness_patches, stage_weather_patches;
    const std::uint32_t modern_clear = disc_id == "ULES01213" ? 0x09A67DC0u
                                       : disc_id == "ULUS10391" ? 0x09A67EC0u
                                                                : 0x09A630C0u;
    const std::uint32_t carve_invuln_damage = disc_id == "ULES01213" ? 0x09A665E4u
                                              : disc_id == "ULUS10391" ? 0x09A666E4u
                                                                       : 0x09A618E4u;
    const std::uint32_t carve_invuln_roar_wind = disc_id == "ULES01213" ? 0x09A666D4u
                                                 : disc_id == "ULUS10391" ? 0x09A667D4u
                                                                          : 0x09A619D4u;
    for (const auto &p : mhf::psp::recomp::region_patches(map_path)) {
        if (p.patch.name.starts_with("mh_smithy_")) {
            MHF_CHECK(p.module == "lobby_task.ovl");
            smithy_patches.insert(p.patch.name);
        } else if (p.patch.name.starts_with("mh_gathering_")) {
            MHF_CHECK(p.module == "executable" && p.patch.kind == mhf::psp::recomp::InstructionPatch::Kind::Call);
            gathering_patches.insert(p.patch.name);
        } else if (p.patch.name.starts_with("mh_carve_invuln_")) {
            MHF_CHECK(p.module == "game_task.ovl" && p.patch.kind == mhf::psp::recomp::InstructionPatch::Kind::Call);
            MHF_CHECK(p.address == (p.patch.name.ends_with("damage") ? carve_invuln_damage : carve_invuln_roar_wind));
            carve_invuln_patches.insert(p.patch.name);
        } else if (p.patch.name.starts_with("mh_modern_carving_")) {
            if (p.patch.name.ends_with("animation_sample") || p.patch.name.ends_with("animation_update")) {
                const bool japan = disc_id == "ULJM05500" || disc_id == "ULJM05500-FUC";
                const auto address = p.patch.name.ends_with("animation_sample") ? 0x0885FA0Cu : 0x088637C4u;
                MHF_CHECK(p.module == "executable" && p.patch.kind == mhf::psp::recomp::InstructionPatch::Kind::Filter);
                MHF_CHECK(p.address == address - (japan ? 8u : 0u));
            } else if (p.patch.name.ends_with("pose_choice")) {
                MHF_CHECK(p.module == "game_task.ovl");
                const std::uint32_t pose_call = disc_id == "ULES01213" ? 0x09AA18ACu
                                                : disc_id == "ULUS10391" ? 0x09AA19ACu
                                                                         : 0x09A9CBACu;
                MHF_CHECK(p.patch.kind == mhf::psp::recomp::InstructionPatch::Kind::Call);
                MHF_CHECK(p.address == pose_call);
            } else {
                MHF_CHECK(p.module == "game_task.ovl");
                MHF_CHECK(p.patch.kind == mhf::psp::recomp::InstructionPatch::Kind::Filter);
                MHF_CHECK(p.address == modern_clear + (p.patch.name.ends_with("action_clear") ? 4u : 0u));
            }
            modern_carving_patches.insert(p.patch.name);
        } else if (p.patch.name.starts_with("mh_sharpness_")) {
            MHF_CHECK(p.module == "executable" && p.patch.kind == mhf::psp::recomp::InstructionPatch::Kind::Call);
            sharpness_patches.insert(p.patch.name);
        } else if (p.patch.name == "mh_combine_rate_done") {
            MHF_CHECK(p.module == "executable" && p.patch.kind == mhf::psp::recomp::InstructionPatch::Kind::Call);
        } else if (p.patch.name == "mh_enemy_damage_apply") {
            MHF_CHECK(p.module == "game_task.ovl" && p.patch.kind == mhf::psp::recomp::InstructionPatch::Kind::Call);
        } else if (p.patch.name == "mh_item_box_update") {
            MHF_CHECK(p.module == "lobby_task.ovl" && p.patch.kind == mhf::psp::recomp::InstructionPatch::Kind::Call);
        } else if (p.patch.name.starts_with("mh_enemy_")) {
            MHF_CHECK(p.module == "game_task.ovl" && p.patch.kind == mhf::psp::recomp::InstructionPatch::Kind::Call);
            guild_scaling_patches.insert(p.patch.name);
        } else if (p.patch.name.starts_with("mh_quest_markers_")) {
            MHF_CHECK(p.module == "lobby_task.ovl" && p.patch.kind == mhf::psp::recomp::InstructionPatch::Kind::Call);
            quest_patches.insert(p.patch.name);
        } else if (p.patch.name == "mh_swamp_effect13_update" || p.patch.name == "mh_swamp_effect19_update") {
            MHF_CHECK(p.module == "game_sub.ovl" && p.patch.kind == mhf::psp::recomp::InstructionPatch::Kind::Call);
            stage_weather_patches.insert(p.patch.name);
        } else if (p.patch.name == "mh_stage_fog_draw" || p.patch.name == "mh_stage_flash_draw") {
            MHF_CHECK(p.module == "executable" && p.patch.kind == mhf::psp::recomp::InstructionPatch::Kind::Call);
            stage_weather_patches.insert(p.patch.name);
        } else if (p.patch.name.starts_with("mh_trace_set_action")) {
            // Dev trace hooks (MHF_TRACE=actions), Japanese releases only.
            MHF_CHECK(disc_id.starts_with("ULJM05500") && p.module == "game_task.ovl");
            MHF_CHECK(p.patch.kind == mhf::psp::recomp::InstructionPatch::Kind::Call);
        } else if (p.patch.name == "mh_minimap_enemy_color") {
            MHF_CHECK(p.module == "executable" && p.patch.kind == mhf::psp::recomp::InstructionPatch::Kind::Call);
        } else if (p.patch.name == "mh_world_draw_begin" || p.patch.name == "mh_world_draw_end" ||
                   p.patch.name == "mh_render_camera_inputs" || p.patch.name == "mh_render_camera_scene") {
            MHF_CHECK(disc_id == "ULJM05500-FUC" && p.module == "executable");
            MHF_CHECK(p.patch.kind == mhf::psp::recomp::InstructionPatch::Kind::Call);
        } else {
            MHF_CHECK(p.module == "executable" && p.patch.kind == mhf::psp::recomp::InstructionPatch::Kind::Call);
            (p.patch.name.starts_with("mh_camera_aspect_") ? aspect_patches : camera_patches).insert(p.patch.name);
        }
    }
    MHF_CHECK(stage_weather_patches == (disc_id == "ULJM05500-FUC"
                 ? std::set<std::string>{"mh_stage_fog_draw", "mh_stage_flash_draw", "mh_swamp_effect13_update", "mh_swamp_effect19_update"} : std::set<std::string>{}));
    MHF_CHECK(sharpness_patches == std::set<std::string>({"mh_sharpness_sword", "mh_sharpness_glow"}));
    MHF_CHECK(gathering_patches == std::set<std::string>{"mh_gathering_prompt_update"});
    MHF_CHECK(modern_carving_patches == std::set<std::string>({"mh_modern_carving_animation_clear",
                                                                "mh_modern_carving_action_clear",
                                                                "mh_modern_carving_animation_sample",
                                                                "mh_modern_carving_animation_update",
                                                                "mh_modern_carving_pose_choice"}));
    MHF_CHECK(carve_invuln_patches == std::set<std::string>({"mh_carve_invuln_damage", "mh_carve_invuln_roar_wind"}));
    MHF_CHECK(quest_patches == std::set<std::string>({"mh_quest_markers_begin", "mh_quest_markers_title", "mh_quest_markers_end"}));
    MHF_CHECK(smithy_patches.size() == 9);
    MHF_CHECK(camera_patches == (camera_mapped ? std::set<std::string>({"mh_camera_buttons_copied",
                                                                        "mh_camera_tilt_preset_chosen",
                                                                        "mh_camera_turn_buttons_test",
                                                                        "mh_camera_turn_amount_chosen"})
                                               : std::set<std::string>{}));
    MHF_CHECK(aspect_patches ==
              std::set<std::string>({"mh_camera_aspect_made", "mh_camera_aspect_reset", "mh_camera_aspect_culling"}));
    MHF_CHECK(guild_scaling_patches ==
              std::set<std::string>({"mh_enemy_hp_begin", "mh_enemy_hp_computed", "mh_enemy_stagger_store"}));
    for (const char *table : {"mh_smithy_panel_layout", "mh_smithy_side_layout", "mh_smithy_question_box",
                              "mh_smithy_skill_info_hint", "mh_smithy_model_scissor", "mh_smithy_panel_draw_entry",
                              "mh_pad_input", "mh_draw_done", "mh_quest_manager", "mh_enemy_species_table",
                              "mh_enemy_manager"}) {
        MHF_CHECK(entries.contains(table) && entries.at(table).has_value());
    }
    MHF_CHECK(entries.contains("mh_smithy_create_info_setup") && entries.at("mh_smithy_create_info_setup").has_value());
    MHF_CHECK(entries.contains("mh_smithy_improve_info_setup") && entries.at("mh_smithy_improve_info_setup").has_value());
}

} // namespace

int main() {
    const auto european = element_value_zero_entries({"en", "fr", "de", "es", "it"});
    const auto japanese = element_value_zero_entries({"ja"});
    const auto all = element_value_zero_entries({"en", "fr", "de", "es", "it", "ja"});

    check_release("ULES01213", european, all);
    check_release("ULUS10391", european, all);
    check_release("ULJM05500", japanese, all);
    // FUComplete keeps the Japanese layout: the same map, plus the words it rewrites at run time ([guards]). The analog
    // camera too: FUComplete rewrites a word of the camera function the call patches are in, which then runs in the
    // interpreter, and the interpreter runs call patches as recompiled code does.
    check_release("ULJM05500-FUC", japanese, all);
    {
        const fs::path fuc = fs::path(MHF_MHFU_REGIONS_DIR) / "ULJM05500-FUC" / "symbols.toml";
        std::set<std::string> modules;
        for (const auto &g : mhf::psp::recomp::region_guards(fuc)) modules.insert(g.module);
        MHF_CHECK(modules == std::set<std::string>({"executable", "arcade_task.ovl", "game_task.ovl", "lobby_task.ovl",
                                                    "option_task.ovl"}));
        MHF_CHECK(mhf::psp::recomp::region_guards(fs::path(MHF_MHFU_REGIONS_DIR) / "ULJM05500" / "symbols.toml").empty());
    }

    return mhf::test::finish("mhfu_region_maps");
}
