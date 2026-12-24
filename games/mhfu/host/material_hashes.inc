#pragma once

// Clean-room deterministic texture-identity -> MaterialClass registry for MHFU.
// Contains ONLY content/CLUT hashes and semantic class labels (zero copyrighted assets or texture data).
//
// How to audit / expand entries:
//   Run with MHF_VK_DUMP_MAT_KEYS=1 to log unique (data_hash, clut_hash, zone, w x h, blended) keys
//   and MHF_VK_DEBUG_MAT=1 to visualize the live R8_UINT MaterialClass buffer on screen.

#include "semantic_scene.hpp"

#include <cstdint>
#include <vector>

namespace mhf::mhfu {

inline std::vector<mhf::psp::MaterialRegistryEntry> material_registry_entries() {
    using MC = mhf::psp::MaterialClass;
    std::vector<mhf::psp::MaterialRegistryEntry> out;
    out.reserve(64);

    auto add = [&](std::uint32_t data_hash, std::uint32_t clut_hash, int zone_hint, MC mat) {
        out.push_back(mhf::psp::MaterialRegistryEntry{data_hash, clut_hash, zone_hint, mat});
    };
    auto add_data = [&](std::uint32_t data_hash, MC mat) {
        out.push_back(mhf::psp::MaterialRegistryEntry{data_hash, 0u, -1, mat});
    };

    add(0xdde85034u, 0xcc3b585fu, -1, MC::SplashAtlas);
    add(0xd5688155u, 0x3bb9f2bbu, -1, MC::SplashAtlas);

    // --- Swamp (Base, Areas 4, 5, 6): Forensically verified Layer-1 water surfaces & Layer-2 additive glints ---
    // Layer 1 (base scrolling water surface sheets):
    //   0xe16eeb4e = Swamp Area 5 (also Desert Area 6) scrolling water sheet (du=+0.002/frame)
    //   0x2d57be4a = Swamp Base / Area 6 scrolling water sheet (du=+0.002/frame)
    //   0x9fb226a7 = Swamp Cave (Areas 3, 7, 9) translucent underground water pools (Z_WRITE=OFF)
    //   0x0df1f49d, 0xd6abf5df, 0xfbe666eb = Swamp poison/marsh pools
    for (std::uint32_t h : {0xe16eeb4eu, 0x2d57be4au, 0x9fb226a7u, 0x0df1f49du, 0xd6abf5dfu, 0xfbe666ebu}) {
        add_data(h, MC::ShallowWater);
    }
    //   0x87d43481 = Swamp Cave (Areas 3, 7) perforated rock floor whose alpha-cutout holes expose planar puddles
    //   0x9dd56203 = Swamp Cave (Area 9) perforated rock floor whose alpha-cutout holes expose planar puddles
    //   0xafee83f1 = Swamp Area 6 mud & puddle floor decal: mostly opaque wet mud, so as ShallowWater the whole tile
    //                became a white mirror; as a cutout it keeps the mud and reflects the hunter and monsters only
    for (std::uint32_t h : {0x87d43481u, 0x9dd56203u, 0xafee83f1u}) {
        add_data(h, MC::CutoutPuddle);
    }
    // Layer 2 (8-frame additive caustic/sparkle atlas strips, du=+0.125/frame; gated on additive blend in VkBackend):
    //   0x775674cb = Swamp Area 5 water sparkle (top half) / tree reflection (bottom half, alpha-blended -> untouched!)
    //   0x008cf22e = Swamp Base water sparkle (top half) / tree reflection (bottom half, alpha-blended -> untouched!)
    for (std::uint32_t h : {0x775674cbu, 0x008cf22eu}) {
        add_data(h, MC::WaterSparkle);
    }
    for (std::uint32_t h : {0x2671fcabu, 0x43816346u, 0x466a0f3bu, 0x4c4070a9u, 0x5c7a440bu, 0xfdf4e43eu}) {
        add_data(h, MC::HazeIgnore);
    }
    for (std::uint32_t h : {0x0a4e0bfdu, 0x0d303d45u, 0x371bc1a7u, 0x707085fbu, 0x87e504e8u,
                            0x8d2eea69u, 0x9db606d6u, 0xa3ed4e5du, 0xa854cb85u, 0xbfe8e04eu}) {
        add_data(h, MC::Foliage);
    }

    // --- Pokke Village & Pokke Farm / Snowy Mountains: Forensically verified Layer-1 water & Layer-2 glints ---
    //   0xf992e123 = Pokke Village mossy green mountain stream (du=+0.001/frame, Z_WRITE=OFF)
    //   0x52f75431, 0xb3842d69 = Pokke Farm lake & Snowy Mtns scrolling base water sheets (du=+0.002/frame)
    //   0xbf303216, 0xe5fe3d0d = Pokke Farm river water variants
    for (std::uint32_t h : {0xf992e123u, 0x52f75431u, 0xb3842d69u, 0xbf303216u, 0xe5fe3d0du}) {
        add_data(h, MC::Water);
    }
    //   0xc2e72331 = Pokke Farm 8-frame additive water sparkle strip (du=+0.125/frame, Z_WRITE=OFF)
    add_data(0xc2e72331u, MC::WaterSparkle);
    for (std::uint32_t h : {0x6070f000u, 0x36b1775fu, 0x399f060au, 0x5cc69a1du, 0xf7e6d1a1u, 0x10a06e90u}) {
        add_data(h, MC::Wood);
    }
    for (std::uint32_t h : {0x93f9e6cdu, 0xbd456c28u}) {
        add_data(h, MC::Metal);
    }
    for (std::uint32_t h : {0x058ca67eu, 0x2868fc9cu, 0x4a330b66u, 0x4e45c94cu}) {
        add_data(h, MC::Foliage);
    }
    // Pokke Village, Pokke Farm, Snowy Mountains & Snowy Peak snowpack (opaque snow & packed-snow floors)
    for (std::uint32_t h : {0xa958b2e2u, 0x9e313131u, 0xf5e738afu, 0x5be2af49u, 0x26e8b80bu, 0x38e5ef19u, 0x81a7dc22u,
                            0x7382ed86u, 0xdaf171fau, 0xde8d9b04u, 0x0663beedu, 0x0bbd1a7eu,
                            0x13cdce33u, 0x374d2237u, 0x37e6e5bau, 0x3a5c4f88u, 0x46ceab0fu, 0x58279c8du,
                            0x61aee177u, 0x76c84131u, 0x7c893bbeu, 0x97ad8819u, 0x9ec99e3eu, 0xc31ff3bdu,
                            0xc950a67au, 0xd1f6ae1eu,
                            0x3069d361u, 0x4a583a08u, 0x4c3effdbu, 0x54cd8dfbu, 0x6f40cf5au, 0xa22d7880u,
                            0xce5009feu, 0xf2cfeab2u,
                            0x01c704cfu, 0x08412a74u, 0x0cd0ea5au, 0x227b93acu, 0x232573b3u, 0x36321728u,
                            0x363b26ccu, 0x3772018bu, 0x496fa3f5u, 0x61aa0309u, 0x620b0f53u, 0x83765e58u,
                            0x98ff7376u, 0x9bde3701u, 0xceec6938u, 0xcf6d6e59u, 0xf4c44c0cu, 0x55df4eb6u,
                            0x347293f5u, 0x3f5ee034u, 0x977434fau, 0xe1540ea3u, 0x130b33cfu, 0x1b16cb5du,
                            0x6df4a785u, 0x6f50c714u, 0x8215a9ecu, 0x8ed0da5du, 0x994ad412u, 0xc25913afu}) {
        add_data(h, MC::Snow);
    }
    // Snowy Mountains Areas 3, 4 & 5 glacial/cracked-ice cave surfaces
    for (std::uint32_t h : {0x750fec80u, 0x86f10a73u, 0x4820ebbdu, 0x3a5661d2u, 0x7625c18au}) {
        add_data(h, MC::Ice);
    }
    // Campfire / torch / hearth flame flipbooks (Pokke Village, Gathering Hall, House hearth, Forest & Hills, Jungle, Volcano)
    //   0x014ca8b4 = Pokke Village & House hearth 4x4 flame flipbook (additive quads)
    //   0x34184b55 = Pokke Gathering Hall hearth & torches 4x4 flame flipbook (additive quads)
    //   (Note: 0x8c8be196 = Pokke House 3-candle dresser strip is intentionally kept native so the 3 tiny wicks don't merge.)
    for (std::uint32_t h : {0x014ca8b4u, 0x34184b55u, 0x64137b4au, 0x30035d49u, 0x16144919u, 0xef42a055u}) {
        add_data(h, MC::Fire);
    }
    // Monster / projectile fireballs (kept native and enhanced with volumetric blackbody plasma/smoke/embers)
    //   0xffbde644 = Yian Garuga / monster orange fireball (additive quads)
    for (std::uint32_t h : {0xffbde644u}) {
        add_data(h, MC::FireBall);
    }

    // --- Volcano & Old Volcano: Molten magma rivers, lava pools & glowing fissure crusts ---
    for (std::uint32_t h : {0xfad46838u, 0x199e285fu, 0x1a3ef7dfu, 0x393eaa8du, 0x67c5bf3fu,
                            0x344e23dfu, 0xdd5f98cau, 0xf7ecb979u, 0x6978d657u, 0xbc4574eau,
                            0x0930b123u, 0x971bcb5cu, 0xab7e755du, 0x165e641eu, 0x278f3116u}) {
        add_data(h, MC::Lava);
    }

    // --- Jungle: Forensically verified Layer-1 river/ocean/cave water, Layer-2 additive glints, and sky/flare cards ---
    //   0x6a7dff00, 0x0d40e304 = Jungle Base Camp beach/ocean & stream water
    //   0x49a84412, 0xbadc0995, 0x9e4268f8 = Jungle Area 3/4/10 ocean Layer-1 water (day & night, du=+0.002/frame)
    //   0x8cbe626d, 0x864671b1 = Jungle Area 7 river/marsh water
    //   0xfa558fc5             = Jungle Area 9 underground cave pool (du/dv=+0.001/frame)
    //   (Note: 0x1ad0f53a and 0xadbbaa85 are Jungle skybox domes, NOT water!)
    for (std::uint32_t h : {0x6a7dff00u, 0x0d40e304u, 0x49a84412u, 0xbadc0995u, 0x9e4268f8u,
                            0x8cbe626du, 0x864671b1u, 0xfa558fc5u,
                            0x919270f5u, 0x35909976u, 0x8294b799u}) {
        add_data(h, MC::Water);
    }
    //   0xc9c4fa61 = Jungle Area 3/4 4-frame additive caustic/glint strip (du=+0.250/frame)
    //   0xd02d5db0, 0x98688529 = Jungle Area 3/4 additive shore-wave/foam overlay sheets
    for (std::uint32_t h : {0xc9c4fa61u, 0xd02d5db0u, 0x98688529u}) {
        add_data(h, MC::WaterSparkle);
    }
    for (std::uint32_t h : {0x5563b924u, 0x84c1a2dau, 0x8c163b48u, 0xc6e5952cu, 0x6c090717u}) {
        add_data(h, MC::HazeIgnore);
    }
    for (std::uint32_t h : {0x8a5659a4u, 0x9b7047bdu, 0xd0a1af47u, 0xe6213b49u, 0xbed82d4au,
                            0x1c7c8702u, 0xa95afca0u, 0xcea4f75bu, 0x3c4ad95cu, 0x614765f5u,
                            0x7ce0b4cdu, 0xeef19cc9u, 0x0b3674fau, 0x2418f7d3u, 0xa4976341u,
                            0x49057e12u, 0x7da95abfu}) {
        add_data(h, MC::Foliage);
    }

    // --- Forest & Hills: Stream/river water, foliage canopies, and sky/flare cards ---
    // Forest and Hills 8 and 10 draw this haze across the view just before the HUD.
    add(0x36f94511u, 0xaa3ac24au, -1, MC::HazeIgnore);
    //   0x09de2e1b, 0x8199e3ba = Base Camp / river scrolling water (dv=+0.004/frame)
    //   0xa1d5b88d, 0xa9884b11 = Area 10 shallow stream & animated pool water
    //   0x89f831a6, 0x29145457 = Area 11 waterfall pool & river water
    for (std::uint32_t h : {0x09de2e1bu, 0x8199e3bau, 0xa1d5b88du, 0xa9884b11u, 0x89f831a6u, 0x29145457u}) {
        add_data(h, MC::Water);
    }
    for (std::uint32_t h : {0x1d5ec56au, 0x3b4db72du, 0xf4e1336au, 0x6b72aef2u, 0x7603cd6au,
                            0xa662b4f0u, 0xfbf5a331u, 0x2d7b5cccu, 0x6bac55bau, 0xdfe024ecu,
                            0xe422c5d5u, 0xd9188898u, 0xeadc99acu, 0x3616db33u, 0x00074bdcu,
                            0x38446f90u}) {
        add_data(h, MC::Foliage);
    }
    for (std::uint32_t h : {0x31d56309u, 0x7f4bc010u, 0xbee06581u, 0xc6d1373eu, 0x712622deu, 0xc372fb49u}) {
        add_data(h, MC::HazeIgnore);
    }

    // --- Desert: Oasis & underground cave water pools + additive sparkle strips ---
    //   (Area 1 shares 0x6a7dff00; Area 6 shares 0xe16eeb4e)
    //   0x9ea469b5 = Desert Area 7 underground oasis pool (dv=+0.001/frame)
    add_data(0x9ea469b5u, MC::Water);
    //   0x1be7fcc9, 0xe1c1dcaf, 0x3378a0e6 = Desert 8-frame additive water sparkle strips (du=+0.125/frame)
    for (std::uint32_t h : {0x1be7fcc9u, 0xe1c1dcafu, 0x3378a0e6u}) {
        add_data(h, MC::WaterSparkle);
    }

    // Known haze / mist textures from MHFU shadow_textures.hpp (clean-room hashes).
    // Tagged as non-surface HazeIgnore so they never receive diffuse SSAO darkening
    // and never overwrite the underlying physical surface MaterialClass in the R8_UINT MRT.
    for (std::uint64_t h : kShadowHazeTextures) {
        const auto data_h = static_cast<std::uint32_t>(h & 0xFFFFFFFFull);
        const auto clut_h = static_cast<std::uint32_t>(h >> 32u);
        add(data_h, clut_h, -1, MC::HazeIgnore);
    }
    for (std::uint64_t h : kShadowAirTextures) {
        const auto data_h = static_cast<std::uint32_t>(h & 0xFFFFFFFFull);
        const auto clut_h = static_cast<std::uint32_t>(h >> 32u);
        add(data_h, clut_h, -1, MC::HazeIgnore);
    }

    // MHFU Jungle & Swamp rain streak/drop overlay textures (blended) -> WeatherSheet so 3D rain replaces them cleanly.
    add(0x1b79291cu, 0x06bca910u, -1, MC::WeatherSheet); // Jungle rain overlay (32x32)
    add(0x9f2b3333u, 0xde8d56d2u, -1, MC::WeatherSheet); // Swamp rain overlay (64x64)

    // Great Forest canopy, ferns and ground cover. Match only the observed palettes.
    add(0xa32ee066u, 0x65c8f386u, -1, MC::Foliage);
    add(0x8fc0e25eu, 0x2cbdc07du, -1, MC::Foliage);
    add(0x451aaf2cu, 0x988b9467u, -1, MC::Foliage);
    add(0xf027bb1du, 0xefe8d094u, -1, MC::Foliage);
    add(0x4c7e021fu, 0x3a65c200u, -1, MC::Foliage);
    add(0x543a77ecu, 0x361f23f2u, -1, MC::Foliage);

    // Swamp lily pads and flowers.
    add(0x456367e5u, 0xd986d100u, -1, MC::Foliage);
    add(0x5e096fb2u, 0xda8f73bdu, -1, MC::Foliage);

    return out;
}

} // namespace mhf::mhfu
