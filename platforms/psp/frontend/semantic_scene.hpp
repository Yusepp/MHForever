#pragma once

// Game-agnostic semantic scene data pushed by a game host (e.g., elemental combat hit flashes,
// boss auras, campfires, area-space camera/wake actors, ground mist profiles, terrain heightfields)
// and consumed by the Vulkan renderer alongside universal GE VFX heuristics.

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace mhf::psp {

struct SemanticPointLight {
    float world_pos[3]{0.0f, 0.0f, 0.0f};
    float radius{120.0f};
    float color[3]{1.0f, 0.7f, 0.3f};
    float intensity{1.0f};
};

// Deterministic visible-surface semantic classes written to the dedicated R8_UINT MRT attachment.
// 0 = Unknown (cleared state / conservative fallback; never color-guessed at runtime).
enum class MaterialClass : std::uint8_t {
    Unknown      = 0,
    Water        = 1,  // Deep/flowing rivers, lakes, ocean beaches (translucent surface)
    ShallowWater = 2,  // Swamp puddles, wet shore mud (opaque/thin water film)
    Snow         = 3,  // Snowpack (restrained AO, sunlit micro-sparkle in Step 4)
    Ice          = 4,  // Ice caves, glaciers
    Metal        = 5,  // Metallic armor, weapons, ironwork
    Wood         = 6,  // Timber, roofs, fences, bridges
    Foliage      = 7,  // Leaves, grass, bushes (attenuated AO, backlit SSS in Step 4)
    Fire         = 8,  // Campfires, torches, fireballs (no diffuse AO)
    Lava         = 9,  // Molten magma (no diffuse AO)
    WeatherSheet = 10, // 2D camera rain/snow/sandstorm sheets (non-surface)
    HazeIgnore   = 11, // Sky/mist/haze cards (non-surface, no diffuse AO)
    WaterSparkle = 12, // Secondary additive water caustic/glint flipbook
    SplashAtlas  = 13, // Shared effect atlas with an authored water-impact tile
    CutoutPuddle = 14, // Alpha-cutout floor whose discarded holes expose a planar reflection puddle
    PoisonWater  = 15, // Toxic water (any water whose own texture is poison purple): drawn as ShallowWater,
                       // shaded as a thick opaque liquid with no mirror and a purple haze over it
    FireBall     = 16, // Monster/projectile fireballs: keep native sprite intact, layer volumetric enhancement
};

// Clean-room texture-identity -> MaterialClass registry entry supplied by the game host.
// Uses composite (data_hash, clut_hash) + optional zone_hint (-1 = any zone) to prevent CLUT/context collisions.
struct MaterialRegistryEntry {
    std::uint32_t data_hash = 0u;
    std::uint32_t clut_hash = 0u; // 0 = match any CLUT (non-indexed or palette-invariant)
    int zone_hint = -1;           // -1 = any zone; >= 0 = specific index into shadow_zone_names
    MaterialClass mat = MaterialClass::Unknown;
};

struct SceneWakeActor {
    float x = 0.0f;
    float foot_y = 0.0f;
    float z = 0.0f;
    float radius = 75.0f;
};

struct GroundMistProfile {
    bool enabled = false;        // false -> ground mist disabled in this zone
    bool ground_mist_only = true;// true -> suppress tall upper-air froxel banks (clean ankle/waist ground mist)
    float base_height_cm = 20.0f;
    float surge_height_cm = 75.0f;
    float base_density = 0.14f;
    float surge_density = 0.34f;
    float wind_x = 0.85f;        // ambient Navier-Stokes breeze (texels/sec)
    float wind_z = 0.45f;
    float tint[3]{1.0f, 1.0f, 1.0f}; // multiplicative mist color tint
};

struct GroundHeightField {
    static constexpr std::uint32_t kSize = 64u;
    static constexpr float kInvalidHeight = -9000.0f; // not probed yet
    static constexpr float kVoidHeight = -9500.0f;    // probed: no walkable ground (off the map, cliff, deep water)
    float origin_x = 0.0f;
    float origin_z = 0.0f;
    float cell_size = 150.0f; // 64 * 150 = 9600 cm (96m x 96m)
    std::uint32_t revision = 0u;
    std::uint16_t area = 0u;
    bool valid = false;
    std::shared_ptr<const std::array<float, kSize * kSize>> heights;
};

struct SceneSnowImpact {
    float x = 0.0f;
    float z = 0.0f;
    float radius = 52.0f;
    float depth = 1.0f;
};

enum class WeatherKind : std::uint8_t {
    None      = 0,
    Rain      = 1, // Velocity-stretched rain streaks + Lagarde puddle ripples + wet sheen
    Snow      = 2, // Gentle ambient drifting snow flurries (e.g., Pokke Village)
    Blizzard  = 3, // High-wind curl-noise diagonal blizzard (e.g., Snowy Peak)
    Sandstorm = 4, // Warm ochre wind-streaked sand grains & ground dust ribbons (e.g., Desert Area 2)
    Embers    = 5, // Rising glowing volcanic embers & drifting ash (e.g., Volcano)
};

enum class CombatVfxKind : std::uint8_t {
    Physical  = 0,
    Fire      = 1,
    Water     = 2,
    Thunder   = 3,
    Dragon    = 4,
    Ice       = 5,
    Poison    = 6,
    Paralysis = 7,
    Sleep     = 8,
};

struct SceneCombatHit {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float dir_x = 0.0f;
    float dir_y = 0.3f;
    float dir_z = 1.0f;
    float strength = 1.0f;
    float color[3]{1.0f, 0.84f, 0.56f};
    CombatVfxKind kind = CombatVfxKind::Physical;
    bool heavy_crit = false;
    std::uint32_t seq = 0u;
};

// A stretch of the crack of a mining spot, in world space (cm).
struct SceneCrackLine {
    std::int16_t ax, ay, az, bx, by, bz;
};

// A mining or bug-catching spot of the area with something left to gather.
struct SceneGatheringSpot {
    float x = 0.0f, y = 0.0f, z = 0.0f; // world position (cm)
    bool bugs = false;                  // otherwise mining
    std::span<const SceneCrackLine> crack; // of a mining spot, in static storage; empty = not known
};

struct SceneCamera {
    static constexpr std::size_t kMaxWakeActors = 16u;
    static constexpr std::size_t kMaxSnowImpacts = 4u;
    static constexpr std::size_t kMaxCombatHits = 8u;
    static constexpr std::size_t kMaxGatheringSpots = 16u; // the game lists up to four in an area
    std::array<float, 16> world_to_eye{};
    bool valid = false;
    std::array<float, 3> hunter_feet{};
    bool has_hunter_feet = false;
    bool hunter_rolling = false;
    std::uint16_t ground_area = 0;
    float ground_mist_weather = -1.0f; // 0..1 when supplied by the game host
    WeatherKind weather_kind = WeatherKind::None;
    float weather_intensity = 0.0f;    // 0..1 precipitation density/strength
    float weather_flash = 0.0f;        // 0..1 lightning flash intensity (from stage flash state)
    std::uint32_t stage_effect_mode = 0u;
    std::int8_t quest_night = -1;      // the active quest's time: 1 = night, 0 = day, -1 = unknown (no quest)
    std::array<SceneWakeActor, kMaxWakeActors> wake_actors{};
    std::uint32_t wake_actor_count = 0u;
    std::array<SceneSnowImpact, kMaxSnowImpacts> snow_impacts{};
    std::uint32_t snow_impact_count = 0u;
    std::array<SceneCombatHit, kMaxCombatHits> combat_hits{};
    std::uint32_t combat_hit_count = 0u;
    std::array<SceneGatheringSpot, kMaxGatheringSpots> gathering_spots{};
    std::uint32_t gathering_spot_count = 0u;
    int gathering_cue_level = 0; // 0 off, 1 subtle, 2 clear
    std::array<float, 3> mining_glow{}; // rgb of the light in the cracks
    GroundHeightField heightfield{};
};

struct SemanticSceneFrame {
    static constexpr std::size_t kMaxLights = 32;
    std::uint32_t light_count{0};
    std::array<SemanticPointLight, kMaxLights> lights{};
};

// Immutable inputs to the render-only camera probe, tied to one published guest scene.
struct RenderCameraInput {
    std::uint64_t flip{};
    std::uint32_t camera{};
    std::uint16_t area{};
    std::array<float, 3> eye{}, target{}, up{};
    std::array<float, 16> view{}, projection{};
    bool has_look_at{};
    bool steered{}; // the player turns this camera around its target
};

} // namespace mhf::psp
