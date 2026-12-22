# Smooth frame rates: the native render clock and frame generation (Vulkan)

Freedom Unite keeps its own clock. The game logic, the GE display lists and the netplay timing tick at ~29.97 Hz as on
the console. Smoothness above 30 fps comes from two layers in the Vulkan backend, both chosen in the launcher (Game
settings → Display) or the in-game Display menu.

## 1. Native render clock (real frames at the GPU's rate)

Always on with the Vulkan renderer. The game's own 30 Hz frame is shown only where no native frame can be drawn
(menus and other 2D screens, loading, frames the game reads back) and by the software renderer. A camera cut is
drawn natively at the new camera only, with no blend across it.

- Each game tick's 3D scene is kept (`vk_native.cpp`: retained scenes). A native render worker draws it again as often
  as the GPU allows, with the camera sampled at the frame's own time inside the window between two ticks.
- Objects move between ticks too (the RT64 / Zelda64Recomp idea, generalized): the draws of two consecutive ticks are
  paired by `frame_matching.cpp` (`Matcher`, known game camera). For skinned draws with matching bone palettes, the GPU
  interpolates bone rotations with quaternion SLERP. Other pairs can blend vertices or use a rigid or affine transform. A draw holds
  at the newest tick when it has no partner, its vertex count changed (particles, ribbons, respawns), it moved too far
  (teleport) or the camera cut. Shadows (sun shadow casters, ray traced shadow BLAS) blend the same way.
  `MHF_NATIVE_OBJECT_BLEND=0` keeps the camera smooth and holds every object (A/B only).
- Effect clocks (draw animation, water, weather, lighting) run on the sampled visual time, not the frame count.
- The guest's own frame is drawn unlit while native frames are shown: it is only kept for what the game reads back
  (render to texture, VRAM copies, the killcam).
- **Frame rate limit**: Off (no limit), Auto (the default), or a cap of 30, 60, 90, 120, 144, 180, 200, 240 or 360 fps
  on the frames shown (`--fps auto|0|30..360`; the launcher stores Auto as 1 and Off as 0).
  - *Auto* picks for the display, from what `VK_EXT_present_timing` reports. Under VRR (G-SYNC, FreeSync:
    `refreshInterval` is `UINT64_MAX`) it caps at refresh − refresh²/3600, NVIDIA Reflex's margin (171 fps at 180 Hz,
    138 at 144 Hz), and presents with FIFO_LATEST_READY or, where that is not offered, MAILBOX: each frame is shown when it is done, inside the VRR
    range, without tearing and without queueing behind V-Sync (Blur Busters' G-SYNC 101 setup). On a fixed or unknown
    refresh it is Off. The last known VRR state survives swapchain recreates, so Auto cannot swing between modes.
  - *Off* presents with MAILBOX: rendering runs past the refresh and each refresh shows the newest frame, without
    tearing. FIFO_LATEST_READY (NVIDIA offers it, RADV does not) would hold frames to the refresh rate instead.
  - *A cap* (and Auto's) starts each native frame late, at the cap's deadline less the measured render time (its mean
    plus twice its mean deviation), so the frame samples the camera as late as it can rather than waiting, finished,
    for its slot (what Reflex removes). Where the render time is steady and well under the period (a desktop GPU at
    171 fps) this saves most of the slack; where it varies (an iGPU near its limit) it starts barely late, and pacing
    stays as before. The present deadline stays as the backstop.
  - Logs: `[vk][swapchain]` (present mode and why, the modes offered, refresh, VRR), `[vk][pace-mode]` (Auto's
    choice), `[vk][present-timing] refresh ... vrr=` (changes) and `[vk][rate]` every 10 s (native fps, display Hz,
    present mode, limit, cap in force, render time, and whether the cap or the refresh holds the rate).
  - With frame generation the limit counts every frame shown, and the display is a limit too: the refresh, or Auto's
    cap under VRR (`FramePacer::generated_cap_fps`). ×N renders a real frame every N periods of it, so ×2 at 120 fps
    renders 60 real frames; Auto shows one frame per period.

## 2. Frame generation (images between real frames)

Menu: **Off / Auto / ×2 / ×3 / ×4** (`vk_frame_gen.cpp`, `shaders/frame_gen.comp`). It needs the native render clock
and `shaderInt64` with 64-bit buffer atomics; without them it stays off.

- The renderer keeps the colour before the HUD, depth and motion for two real frames, A and B. When the game
  draws the HUD into a separate target, the renderer composites it after upscaling and frame generation.
  Otherwise it compares the pictures before and after the HUD draw.
- Motion is exact geometry motion, not optical flow: camera reprojection plus each paired object's own motion (the
  same per-vertex or rigid delta that blends it), written to an object-motion target by `ge_draw.frag`. The same
  vectors feed FSR4. Each generated frame forward-splats A's and B's pixels to its time (64-bit
  depth/motion atomics), fills disocclusions from the side that sees them, and blends A and B
  where both agree on depth. At a moving edge, measured motion from B back to A takes priority over an older
  prediction at similar depth. This keeps the old silhouette from covering newly visible scenery.
- **×N**: N frames per real frame, evenly spaced at real interval / N. The real frames sample the game evenly too, by
  their mean interval, whatever moment each one starts. It never makes more frames than the screen shows: past the
  refresh they were dropped unevenly, which looked like judder.
- **Auto**: one frame per screen refresh (or per period of a lower cap) on a content clock (`frame_gen_clock.hpp`),
  whatever the real frame rate: up to six generated frames per real frame, made three at a time into the same images.
  Every frame advances the content by the same amount; the clock runs up to 3% fast or slow to keep just enough frames
  waiting that the next real one is ready in time.
- The present worker thread shows every frame, so a busy game tick cannot delay one. The next real frame starts just
  before the GPU runs out of work, and the game's display lists give way for it.
- An object's motion past the previous tick's pose goes on along the same path. Over more than two ticks it is unknown,
  and the new frame is shown alone.
- Moved pictures are sampled with Catmull-Rom: bilinear made generated frames softer than real ones, a flicker.
- No generation across a camera cut, area change, 2D screen or killcam. The in-game menu is drawn over the generated frames.

## 3. Upscalers

**Off / FSR4**: FSR4 is HelixSR's HLX FSR 4 (AMD's FSR 4.1.2 Lite network; installed by the launcher, never
shipped with the game). It is a Windows Vulkan DLL: the Windows game loads it from `<data>/plugins/helixsr` itself, the
Linux game through the `plugins/fsr` bridge (`third_party/ffx_vk_linux`). It takes the motion vectors plus a reactive
mask for fire, sparks, particles, rain and water (`motion_vectors.comp`). Antialiasing (Off / FXAA / SMAA) applies when no upscaler is on.

## Measuring

`MHF_PACE_TRACE=1` prints a per-second pace summary (`=2` adds per-frame lines); `scripts/pace_report.py <game.log>`
digests a log per area and per mark (F9 or L3+R3 in game). With frame generation and a surface that reports display
times, its `motion` line is the share of shown frames whose content advanced as much as their time on screen.
