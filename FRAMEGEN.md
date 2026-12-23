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
- **Early camera** (input delay): the view between two ticks is drawn a whole tick after the game has turned the
  camera, but the camera of the next tick is known by then. While the player has the camera, the turn around the hunter
  shows from it, 33 ms sooner; the hunter, the monsters and the world keep their own time (`newest_turn`). Scripted
  cameras, cuts and area changes are as before. What the game puts right before the eye (an area's tint: a sheet over
  the whole screen) stays with the camera (`NativePair::eye_fixed`). `MHF_TEST_LATE_CAMERA=1` turns it off (A/B only).
- Objects move between ticks too (the RT64 / Zelda64Recomp idea, generalized): the draws of two consecutive ticks are
  paired by `frame_matching.cpp` (`Matcher`, known game camera). For skinned draws with matching bone palettes, the GPU
  interpolates bone rotations with quaternion SLERP. Other pairs can blend vertices or use a rigid or affine transform. A draw holds
  at the newest tick when it has no partner, its vertex count changed (particles, ribbons, respawns), it moved too far
  (teleport) or the camera cut. Shadows (sun shadow casters, ray traced shadow BLAS) blend the same way.
  `MHF_NATIVE_OBJECT_BLEND=0` keeps the camera smooth and holds every object (A/B only).
- Every tick's scene is taken over, even when real frames slow down and none starts in time to draw it: when the next
  scene arrives first, the waiting one becomes the active scene there and then (`activate_native_scene(true)`). Dropped,
  it left the next scene nothing to pair with, and the characters jumped under a smooth camera. A fourth vertex
  buffer (`native_raw_spare_`) lets a scene be prepared while the GPU, running behind, still reads the oldest one.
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
    choice), `[vk][present-timing] refresh ... vrr=` (changes), `[vk][pace]`
    (`step_error_*`: how far each step of motion on screen is from the time it was shown for; under 2 ms is even) and `[vk][rate]` every 10 s (native fps, display Hz,
    present mode, limit, cap in force, render time, and whether the cap or the refresh holds the rate).
  - ×N with the limit Off, or above the refresh, is held only by that limit and the GPU (`FramePacer::past_refresh`),
    as in games without V-Sync: MAILBOX, and each refresh shows the newest frame. Newer real frames give less input
    delay, but frames are skipped unevenly, so motion is less even than with the limit on Auto.
  - Otherwise the limit counts every frame shown with frame generation, and the display is a limit too
    (`FramePacer::generated_cap_fps`): the refresh for Auto, which fills every one; for ×N the refresh, or the Auto
    limit's cap under VRR. ×N renders a real frame every N periods of it, so ×2 at 120 fps renders 60 real frames.
  - Frame generation presents with FIFO, which shows every frame, except under VRR for ×N and for Auto with a limit
    below the refresh: there MAILBOX lets the display follow the frames (`fg_wants_fifo`). Under Gamescope a display
    that reports VRR may still step at its refresh, and ×N just below it then holds a frame for two refreshes several
    times a second. `FixedRefreshCheck` sees that in the scanout times within a second or two, and ×N then shows one
    frame each refresh through FIFO, as without VRR. Made as fast as they are shown, frames would keep any
    queue there for good (two to three refreshes of input delay), so real frames start up to 1/64 of their period later
    until they wait about one refresh (`DisplayQueue`).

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
  where both see the same surface: the same depth, moving the same way (depth alone cannot tell a foot from the
  ground behind it). B's motion says where in A each of its surfaces was (the claims); A adds only the surfaces that
  nothing in B claims. Their motion is a guess, and used for the rest it drew a second foot beside the real one.
- A real frame starts just before the GPU runs out of work, counted from when the GPU really finished the last one
  (`note_fg_done`) and by its whole time per frame. Our own timestamps miss the game's frame and the compositor: guessed
  from those, each frame started too early and waited a whole turn on the GPU, showing older input.
- **×N**: N frames per real frame. The real frames sample the game evenly, by their mean interval, whatever moment each
  one starts, and every frame is shown at its content time plus one delay (`FrameShowClock`), which settles where about
  one frame in fifty is late. It makes more frames than the screen shows only when the frame rate limit allows it:
  past the refresh they are dropped unevenly, which looks less smooth.
- **Auto**: one frame per screen refresh (or per period of a lower cap) on a content clock (`frame_gen_clock.hpp`),
  whatever the real frame rate: up to six generated frames per real frame, made three at a time into the same images.
  Every frame advances the content by the same amount; the clock runs up to 3% fast or slow to keep just enough frames
  waiting that the next real one is ready in time. Frames that wait in the display's own queue beyond that are drained
  as for ×N, by showing them up to 1/64 further apart.
- The present worker thread shows every frame, so a busy game tick cannot delay one. The next real frame starts just
  before the GPU runs out of work, and the game's display lists give way for it.
- When a game tick falls between two real frames, an object's older pose comes from the previous tick's own pair, the
  pose that frame was drawn with; carrying the current path on instead tore moving limbs. Over more than two ticks the
  motion is unknown, and the new frame is shown alone.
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
