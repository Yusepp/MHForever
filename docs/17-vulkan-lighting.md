# 17 — Material-aware Vulkan lighting

The first milestone is to make the hunter read clearly against the ground
as the camera moves between shade and sunlight. Preserve the game's palette,
painted shading and weather. Start with the existing Vulkan passes and the
verified surface registry. This branch requires no new texture pack,
inference service, recording or manual classification.

[Renderer notes](../VULKAN.md) · [Native frames and presentation](../FRAMEGEN.md)

## Starting point

The PSP geometry pass writes colour and a packed material byte. Colour can
already include vertex lighting, texture effects and shadows. For example,
estimating reflectance from a shaded wall can darken the torchlight added to
it. This is a risk to measure before changing the shading model.

The material audit is complete for this iteration. Eight new texture and
palette pairs select foliage in Great Forest and Swamp. In 812 archived
primary frames they covered 0.63% of texture-keyed pixels, including 4.24%
on the Great Forest route and 2.91% on the Swamp baseline. These figures
measure surface coverage only. Review individual entries again if a
specific rendering defect warrants it. Keep unknown surfaces on their
existing path. Never promote a debug proposal during a draw.

### Current pass relationships

Paths below are relative to [the Vulkan backend](../platforms/psp/frontend/backends/vulkan/).

| Input | Current use | First question to test |
|---|---|---|
| PSP colour and material | `shaders/ge_draw.frag` and `shaders/ge_draw_water.frag` supply the scene and surface identity | Which pixels still have reliable ownership after blending? |
| AO, contact and sun | `shaders/lighting_composite.comp` multiplies three tinted attenuation terms | Does a hunter's foot darken twice on an already shaded floor? |
| Probe GI | `rt_gi_factor` modulates the ambient share based on sun visibility | Does the ratio change abruptly at a wall, zone boundary or history reset? |
| Hemisphere and local lights | The composite adds ground bounce and limits local light by remaining headroom | Does a stationary light produce a moving seam as the camera turns? |
| Screen-space bounce | `shaders/ssgi_source.comp` and `shaders/ssgi_bounce.comp` feed an additive term | Does the term duplicate probe lighting or disappear at screen edges? |
| Surface exceptions | Water skips AO and contact. Snow and foliage soften occlusion. Leaves also receive backlight. | Do these rules survive camera movement and weather changes? |
| Ground mist and fog | `vk_froxel_fog.cpp` uses separate ground and volume sampling sets | Can fog share incident light without sampling a surface correction ratio? |

## Implementation order

| Phase | Deliverable | Prerequisite | Status |
|---|---|---|---|
| 1 | Reproducible lighting breakdown and a grounding test (`MHF_VK_DEBUG_LIGHTING`, `+Y down` `sun_dir_view`/`world_up_view` fix) | Existing renderer | Done |
| 2 | Reliable surface inputs and conservative fallbacks (discontinuity-safe depth normals, tess edge crack fix, `basecolor`/`normal`/`fallback` diagnostics) | 1 | Done |
| 3 | Stable shadows, indirect light and surface response (linear-depth `gtao_denoise`, RT/SSGI non-duplication, `local`/`emission` diagnostics) | 1–2 | Done |
| 4 | Indirect light for mist (`gi_sample_medium` isotropic probe GI in `froxel_inject.comp`, half-rate volume guard) | 3 and valid probe data | Done |
| 5 | Local environment reflections and weather-driven wetness (smoothed wetting/drying, `eval_local_env`, verified metal & wet wood Fresnel) | 2–3, evidence of a visible gap | Done |
| 6 | Shared sky, weather and exposure inputs (unified `gi_light()` moonlit/rain atmosphere, lightning excluded from slow probes) | 3, with checks against 4–5 when enabled | Done |
| 7 | Optional ray-traced reflections (selective 1-ray half-res RT reflections on verified metal & wet wood with Phase 5 fallback + `refl` diagnostic) | 5–6 and demonstrated benefit over the fallback | Done |

Start with phases 1–3. Each subsequent phase needs its own visual and
timing evidence before it becomes a default. Stop at the existing fallback
if an experiment adds artifacts or has no clear benefit during motion.

## Phase 1 — Isolate ambient light and contact shadows

1. Replay the existing Great Forest route and Swamp baseline in isolated
   profiles. Start at native cadence with frame generation off. Record
   the stage, zone, camera, weather, exposure and visible material mask.
   Match visible geometry across runs. A matching input poll alone can
   land in a different zone.
2. Trace the effect mask in `vk_lighting.cpp` through the GTAO, shadow,
   probe and composite passes. The legacy `vkSpecular` bit participates in
   the Ambient preset. Record every term it gates before changing it.
   Keep the retired bit 12 unused.
3. Add a developer-only selector for original scene colour, AO, contact,
   sun visibility, probe ratio, screen-space bounce and final linear colour.
   Reuse existing debug output and the existing material view. Avoid a
   second render target or readback in normal play. Display neutral factors
   as one and additive terms as zero when unavailable.
4. Hold grading, exposure and weather constant. Compare AO alone, contact
   alone, both, then neither. Repeat with probe GI and screen-space bounce
   individually and together. Run the non-RT path first. Check the hunter's
   feet, a tree silhouette, water edges and a shaded wall through a camera pan.
5. For each region record median linear luminance, near-black pixel share,
   and frame-to-frame changes after matching motion. Inspect the corresponding
   masks for background contamination. Separate temporal instability from
   legitimate occlusion. Keep the report and images in private HTML.

**First patch sequence**

- [ ] Record the reference runs and document the active switches.
- [ ] Add the diagnostic selector and test its disabled and missing-input paths.
- [ ] Reproduce a specific failure and isolate the smallest responsible term.
- [ ] Change only that term. Repeat the same runs, including an off/on/off cycle.

Do not rebalance the whole scene to hide a local defect. If the measured
terms already behave correctly, keep the baseline and move to phase 2.

## Phase 2 — Verify base colour and geometry normals

**Goal.** Provide trustworthy inputs for each lighting term. A valid material
class alone does not establish that the draw contains an unlit texture or a
usable normal.

1. Trace representative draws through `ge_draw.frag` and
   `ge_draw_water.frag`. For each texture environment mode, document which
   values precede vertex lighting, fog and blending. Preserve intentional
   palette and vertex tint. Mark inseparable baked lighting as uncertain.
2. Recover base colour only for verified combinations. Keep the original
   scene colour available. Do not divide by a near-black vertex colour to
   guess the original texture.
3. Verify normal space and skinning before passing normals to lighting.
   Compare against depth-derived normals on flat walls and moving actors.
   Reject depth discontinuities and degenerate vectors. Keep the existing
   water normal path and handle two-sided leaves explicitly.
4. Audit the packed material byte before allocating bits. Both nibbles
   already carry information. Prototype extra storage only for values that
   cannot be derived cheaply. Compare bandwidth, memory and GPU time at
   native and upscaled resolutions before choosing a format.

| Missing information | Fallback |
|---|---|
| Base colour | Existing scene-colour estimate for legacy terms |
| Reliable normal | Existing shading, suppress new sharp highlights |
| Surface ownership after blending | Preserve the composited PSP result |

**Acceptance**

- [ ] Diagnostic views expose base colour, normal direction and fallback use independently.
- [ ] Moving a light changes shading while recovered base colour remains stable on a fixed surface.
- [ ] Camera rotation, animated equipment and mirrored geometry preserve normal orientation.
- [ ] Clear draws, alpha tests, texture modes and the disabled path match the reference.

## Phase 3 — Balance diffuse and specular lighting

**Goal.** Keep the original art direction while preventing duplicate light
contributions. Limit energy conservation claims to the new lighting terms.
The original baked scene cannot be decomposed exactly.

1. In `lighting_composite.comp`, inventory the original scene, sun visibility,
   ambient modulation, local lights, screen-space bounce, probe GI, emission
   and highlights. Add a diagnostic view that isolates each contribution
   before exposure and tone mapping.
2. Keep the original lit scene as the baseline. Apply probe ratios to the
   ambient share once. Check whether screen-space bounce and probe lighting
   describe the same light before combining them. Test each independently.
3. Preserve painted highlights and shadows when applying local lights.
   Check the same walls from several angles for visible triangle boundaries.
4. For contact shadows, inspect the depth and normal rejection in
   `gtao.comp` and `gtao_denoise.comp`. Start with a moving hunter on
   uneven terrain. If a halo follows the silhouette, compare full-resolution
   depth with the half-resolution taps before changing shadow strength.
   Preserve the material exemptions for water, lava and fire.
5. For probe instability, compare the probe-only result with the contact-ray
   resolve. Check validity near walls and after camera cuts. Invalidate
   stale history before increasing the number of rays. Check the same path
   with screen-space bounce disabled and with ray tracing unavailable.
6. Verify existing leaf transmission in Great Forest from both sides of
   a canopy. Keep branch silhouettes and alpha-tested holes stable.
   Compare snow in light and shade without lifting the whole shadow floor.
7. Keep emission visible in shade. Test the response to a moving light on
   neutral surfaces with exposure locked.

**Acceptance**

- [ ] Synthetic tests produce finite values and no unexplained energy gain.
- [ ] A torch crossing a shaded wall produces one continuous lighting response.
- [ ] Dark armour stays readable, snow retains detail and emissive surfaces remain visible in shade.
- [ ] GI, AO and contact-shadow toggles can be compared independently without applying a term twice.

## Phase 4 — Share indirect lighting with fog and particles

**Goal.** Let surrounding surfaces influence mist and smoke while keeping
the current ambient model available when probe data is missing.

1. Trace `rt_gi_probes.comp`, `rt_gi_reduce.comp` and `rt_gi_common.glsl`.
   Identify which values represent incident light and which are surface
   correction ratios. Fog has no surface normal. Derive a low-frequency
   directional average suitable for scattering.
2. In `froxel_inject.comp`, reconstruct the sample position in the same
   coordinate system as the probes. Reject stale zones and invalid cells.
   Fade toward the current fog ambient near the grid boundary and when
   confidence falls. Start with a coarse sample shared by nearby froxels.
3. Apply indirect illumination to in-scattering. Preserve extinction,
   direct sunlight, light visibility and the existing integration step.
   Match the distant analytic fog at the volume boundary.
4. Start with one smoke effect whose world position is known. Sample the
   medium lighting before blending. Preserve additive flame cores, sparks,
   UI and any particle whose position cannot be reconstructed reliably.
5. Check pass ordering in `vk_lighting.cpp`. If current probes are unavailable
   at injection time, use a completed valid history or the existing ambient.
   Avoid a CPU wait or a dependency cycle.

**Acceptance**

- [ ] Swamp mist changes smoothly between canopy and open ground without visible grid cells.
- [ ] Smoke receives local colour without brightening its own emitter twice.
- [ ] Zone changes, camera cuts and disabling RT leave no stale tint.
- [ ] Both fog quality levels and the non-RT path remain usable. Record injection and integration costs separately.

## Phase 5 — Add local reflections and weather-driven wetness

**Goal.** Give reflective surfaces a stable off-screen environment. Diffuse
irradiance probes lack the directional detail needed for sharp reflections.

1. Prototype one local environment capture in a bounded outdoor area.
   Verify that geometry outside the camera view is available before relying
   on a cubemap. If captures are incomplete, keep the analytical sky and
   ground approximation for missing directions.
2. Exclude HUD, transient effects and recursive reflections. Blend overlapping
   captures by position and confidence. Invalidate them on area changes and bound update work per
   native frame.
3. Reuse the water shader's screen-space hit checks where suitable. Reject
   off-screen, self-intersecting and depth-inconsistent hits. Blend toward
   the local environment as hit confidence drops.
4. Derive wetness from precipitation, exposure, surface orientation and
   material eligibility. The composite already darkens some opaque,
   nearly horizontal outdoor surfaces with unknown material. Preserve
   that baseline and avoid stacking a second rain term on it. Start with
   verified wood. Stone has no dedicated class. Use gradual
   wetting and drying, and avoid persistent state on moving objects until
   stable object identity is available.
5. Keep standing water and puddles on their existing path so a surface receives only one reflection.

**Acceptance**

- [ ] Rotating the camera moves a reflection off screen without a black edge or abrupt brightness jump.
- [ ] Rain affects exposed ground while sheltered interiors, UI and dry equipment remain unchanged.
- [ ] Verified wood, metal and water remain distinguishable at grazing angles.
- [ ] Capture memory, filtering cost and worst update frame are recorded. No invalid capture survives a zone change.

## Phase 6 — Unify atmosphere, sky and weather lighting

**Goal.** Make the sun, sky, fog, probe updates and reflections agree on
the same environment during transitions.

1. Inventory area overrides in `lighting_zone.hpp` and the values uploaded
   by `vk_lighting.cpp`. Document coordinate space, colour space, units and
   update cadence for each consumer. Preserve intentional area-specific art.
2. Resolve a consistent set of environment values once per native frame.
   Extend existing parameters where possible. Derive horizon, zenith,
   ground tint and atmospheric scattering from the same area and weather state.
3. Feed the resolved values to water, fog, surface lighting, probe misses
   and local reflection fallbacks. Keep lighting scene-linear and apply
   display exposure at the existing output stage.
4. Separate gradual weather changes from abrupt zone changes. Blend slow
   changes while refreshing cached lighting. Discard incompatible history
   on a zone switch. Avoid baking a one-frame lightning flash into a
   slowly refreshed probe grid.
5. Compare fixed-exposure captures first, then enable automatic exposure.
   Check that generated presents reuse the native lighting state without
   advancing weather or probe updates.

**Acceptance**

- [ ] Water, distant haze and metal reflect compatible sky colours in the same frame.
- [ ] Cave entrances retain intended contrast. Changing zones produces no previous-area illumination.
- [ ] Lightning fades without lingering probe colour or repeated exposure pulses.
- [ ] The same native-frame sequence gives consistent environment values with frame generation on and off.

## Phase 7 — Trace selective specular reflections

**Goal.** Recover important off-screen reflections on smooth surfaces while
bounding GPU cost. Keep phase 5 as the complete fallback.

1. Check device support in `vk_context.cpp` and the actual acceleration
   structure contents in `vk_shadows.cpp`. Verify which static geometry,
   moving characters and cutouts are available. A shadow caster may lack
   enough information to shade a reflection.
2. Select eligible pixels by verified class, projected
   contribution and screen-space miss confidence. Begin with polished
   armour and verified wet surfaces. Skip invalid normals, sky, HUD and blended effects.
3. Prototype a reduced-resolution pass with one bounded ray per selected
   sample. Offset the origin using geometric orientation and scene scale.
   Reject self-hits and unsupported geometry. Compare with full resolution
   on thin silhouettes before choosing the sampling rate.
4. Reuse verified hit attributes from `rt_gi_trace.glsl` where available.
   Shade one bounce using direct light and cached indirect illumination.
   On a miss or unreliable hit, use the local environment. Never recurse
   into the current reflection image.
5. Reproject using native-frame motion and depth. Reject history on changes
   in normal, material, hit distance or zone. Limit history on
   moving reflectors and disocclusions. Use a spatial fallback when object
   motion is unavailable.
6. Blend screen-space, ray-traced and environment estimates by confidence.
   Apply the surface response once. Profile ray count, traversal, shading,
   filtering and history memory separately before expanding coverage.

**Acceptance**

- [ ] An off-screen object present in the acceleration structure appears on a valid reflector.
- [ ] Fast camera turns and animated armour produce no persistent trails or self-reflection streaks.
- [ ] Unsupported devices and failed optional allocations fall back cleanly to phase 5.
- [ ] Disabling reflections removes dedicated tracing and filtering work. Existing RT shadows and GI still function independently.

## Resource ownership and frame timing

- Keep debug recording off the normal frame path. Do not copy captures or
  raw game data into the repository. Keep diagnostics outside saved profiles.
- For each new image, document producer, consumer, layout, stage and access.
  Batch barriers at pass boundaries. Preserve bindless set 0 and use existing
  descriptor helpers. Never rewrite a set referenced by an in-flight frame.
- Use move-only named images and buffers. Release partial allocations before
  returning to the fallback. Retire submitted resources through the existing
  queue after the last recording or retained scene that can reference them.
  Never wait for device idle during a frame.
- Update histories once per native frame. Invalidate them on camera cuts,
  area changes, incompatible resolution changes and feature toggles.
  Test transitions between ground-only and full volumetric fog.
- Keep Vulkan 1.3 without hardware ray tracing functional. An optional
  allocation failure must leave the preceding quality level usable.

## Verification and rollout

Use the same camera path, area, equipment, weather, resolution and quality
settings for each comparison. Keep game-derived captures and logs local.
Record the commit, GPU, driver, native frame count and warm-up period.

| Scenario | Primary checks |
|---|---|
| Forest and Hills, areas 8 and 10 | Haze classification, foliage coverage, temporal stability |
| Jungle, canopy to clearing | Ambient transitions, probe visibility, foliage transmission |
| Swamp, low camera over water | Mist, reflection boundaries, wetness and blending |
| Snow in sun and shadow | Highlight detail, ambient balance and exposure |
| Cave or volcanic area | Emission, smoke, local lights and light leaks |
| Moving hunter and monster | Skinning, normal orientation, motion and disocclusion |

For each phase, compare the existing path, the enhanced path and the
enhancement disabled again. Use the software backend to check PSP behaviour.
Exercise RT off and on where supported, native rendering and upscaling,
and frame generation off and on. Record unavailable combinations explicitly.

- [ ] Build affected targets, run focused tests and regenerate embedded SPIR-V for changed shaders.
- [ ] Check Vulkan validation, synchronization, resize, area reload and shutdown.
- [ ] Record median and p99 native GPU frame time, per-pass timings, peak memory and update spikes. Keep generated presents separate.
- [ ] Set a cost budget from baseline variance and available frame time before enabling a feature by default.
- [ ] Document verified behaviour and limitations in [VULKAN.md](../VULKAN.md) as each phase lands.
