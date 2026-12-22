# Vulkan backend — original design notes

This is the original proposal from `feat/vulkan_backedn`. The OpenGL audit and the milestones below describe
the starting point. The fork now ships Vulkan 1.3 and a software renderer. See the
[runtime guide](docs/05-runtime-hle.md) for the current rendering path and [frame timing](FRAMEGEN.md)
for native rendering, frame generation and FSR4.

## 1. Original OpenGL 3.3 backend

The original hardware renderer lived in `platforms/psp/frontend/gl_backend.cpp` (6,561 lines) behind the [`mhf::psp::gpu::Backend`](platforms/psp/gpu/backend.hpp) interface and was wired through [`platforms/psp/frontend/psp_frontend.cpp`](platforms/psp/frontend/psp_frontend.cpp) and [`core/host/sdl_host.cpp`](core/host/sdl_host.cpp).

### 1.1 What `GlBackend` Currently Does
- **Context & Threading:** Owns a single-threaded OpenGL 3.3 Core context on the GE thread (`SDL_WINDOW_OPENGL`, `SDL_GL_CreateContext`, `SDL_GL_SetSwapInterval(0)`).
- **GE Pipeline Boundary:** [`gpu::Ge`](platforms/psp/gpu/ge.hpp) executes PSP display lists, decodes vertices, runs transform/lighting/clipping, and emits screen-space primitives (`triangle`, `triangle_unclipped`, `sprite`, `block_transfer`, `flush`, `present`) to `gpu::Backend`.
- **Render Passes & Shaders (7 GLSL 330 programs):**
  1. `kDrawVertex` / `kDrawFragment` — Main PSP draw uber-shader (screen-space `GpuVertex`, 5 texture env modes, specular, fog, alpha test with bitmask, z-range clip, clear mode).
  2. `kShadowMapVertex` / `kShadowMapFragment` — Sun-space shadow map + scenery-kind mask (up to 8192×8192) with alpha-tested foliage cutouts and slope depth push.
  3. `kShadowFactorFragment` — Full/half-res shadow evaluation (eye-space depth reconstruction, 8-tap blocker search, 16-tap variable-penumbra PCF, 12-tap player shadow map).
  4. `kShadowFacingVertex` / `kShadowFacingFragment` — Sun-facing shading & air-clear geometry pass against scene depth.
  5. `kShadowApplyFragment` — 3×3 scenery blur + depth-aware bilateral upsample.
  6. `kPresentVertex` / `kPresentFragment` & `kOverlayFragment` — Letterboxed/widescreen final presentation + premultiplied RGBA system dialogs, in-game menu, hunting horn songs, sharpness bar, and gathering hints.
  7. `kBlurVertex` / `kBlurFragment` — Two-pass separable 5-tap Gaussian blur for the in-game menu backdrop (the game runs on behind it, native frames and HUD included).
- **Non-GL Logic Currently Embedded Inside `gl_backend.cpp` (~65% of the file):**
  - Texture pack lookup, hash matching, KTX2/PNG background decoding, and HD text glyph sheet polling.
  - HUD scaling (`size_hud`), widescreen 2D/weather heuristics (`overlay_stretch`, `figure_draws_`).
  - Projected shadow zone detection, sun-angle tables, caster classification, and player piece pairing.
  - Frame interpolation tape recording, `v2` draw matching ([`frame_matching.hpp`](platforms/psp/frontend/frame_matching.hpp)), and `place_v2` vertex re-projection.

### 1.2 Structural Bottlenecks in OpenGL 3.3
1. **Per-batch CPU & driver state thrashing:** Every batch in `emit_state()` (`gl_backend.cpp:4150`) issues `glUseProgram`, `glBindVertexArray`, `glBindTexture`, `glTexParameteri` (mutating texture-object sampler state!), `glBindFramebuffer`, ~15 individual `glUniform*` calls, `glBufferData(..., GL_STREAM_DRAW)` (driver-managed buffer orphaning), and `glDrawArrays`.
2. **Single-threaded GE + Frame Interpolation contention:** Because OpenGL contexts are bound to one thread, `render_between()` and `place_v2()` execute on the same GE thread that processes the next 30 Hz game display list. As noted in [`docs/10-roadmap.md`](docs/10-roadmap.md), heavy scenes spend ~10 ms/frame in GE + GL submission, capping 180 fps at ~150 fps and causing frame-pacing jitter.
3. **CPU-bound `place_v2` & shadow uploads:** Every intermediate frame (`t = 1/N .. (N-1)/N`) re-projects all interpolated vertices on the CPU and re-uploads them to the GPU; shadow caster geometry is likewise re-uploaded from CPU vectors every flip.
4. **Implicit synchronization & driver stalls:** Render-to-texture self-sampling, `glBlitFramebuffer` block transfers, and `glReadPixels` (`copy_shown_to_vram`, `MHF_GL_READBACK=1`) rely on opaque driver hazard tracking and synchronous CPU stalls.
5. **No persistent shader/pipeline cache:** GLSL text is compiled on every startup, and state-dependent driver recompilations happen lazily mid-frame.
6. **Opaque VRAM management & uncompressed texture packs:** Texture packs (2–4 GB of KTX2/PNG) are decoded to uncompressed RGBA8 on CPU threads and uploaded synchronously on the GE thread via `glTexImage2D`, consuming 4×–6× more VRAM than necessary and causing zone-entry micro-stutters.

---

## 2. Target Vulkan Version, Extensions & Dependencies

### 2.1 Target API Baseline: **Vulkan 1.3** (with Optional **Vulkan 1.4** Fast Paths)
Vulkan 1.3 eliminates almost all legacy Vulkan 1.0 boilerplate (`VkRenderPass`, `VkFramebuffer`, legacy barriers) and is supported on every target platform: Linux (Mesa RADV/ANV/NVK, Bazzite/Steam Deck, NVIDIA 515+) and Windows 10/11 (AMD, NVIDIA, Intel).

#### Mandatory Vulkan 1.3 Core Features
| Feature | Purpose in MHForever |
| :--- | :--- |
| **Dynamic Rendering** (`VK_KHR_dynamic_rendering`) | Zero `VkRenderPass` / `VkFramebuffer` object explosion when switching PSP render targets, shadow maps, blur targets, or changing internal resolution live (1×–10×). |
| **Synchronization2** (`VK_KHR_synchronization2`) | Clean `VkImageMemoryBarrier2` / `VkDependencyInfo` for render-to-texture self-sampling, shadow passes, and async compute/transfer barriers. |
| **Timeline Semaphores** (`VK_KHR_timeline_semaphore`) | Single monotonic timeline per queue (graphics, transfer, compute/present) replacing binary fence juggling. |
| **Descriptor Indexing** (`VK_EXT_descriptor_indexing`) | Global bindless `texture2D[]` array (`PARTIALLY_BOUND`, `UPDATE_AFTER_BIND`, `RUNTIME_DESCRIPTOR_ARRAY`, `SAMPLED_IMAGE_ARRAY_NON_UNIFORM_INDEXING`). |
| **Buffer Device Address** (`VK_KHR_buffer_device_address`) | 64-bit GPU pointers (`VkDeviceAddress`) for per-batch draw parameters, vertex streams, and compute-shader interpolation buffers — zero uniform descriptor sets. |
| **Extended Dynamic State 1 & 2** (core in 1.3) | Dynamic viewport, scissor, depth test/write/compare op, cull mode, primitive topology — slashes graphics pipeline permutations. |
| **`depthClamp` & `samplerAnisotropy`** | Exact parity with `GL_DEPTH_CLAMP` and up to 16× anisotropic filtering on texture packs. |

#### Optional Extensions & Vulkan 1.4 Fast Paths (Detected at Startup, Graceful Fallback)
| Extension / Feature | Benefit When Present | Fallback |
| :--- | :--- | :--- |
| **`VK_EXT_extended_dynamic_state3`** | Dynamic blend enable, blend equations, blend factors, and color write mask — collapses PSP blend/mask states to **1 pipeline per shader specialization**. | Small cached pipeline map keyed by `(blend_state, color_mask)`. |
| **`VK_KHR_dynamic_rendering_local_read`** (Vulkan 1.4 core) | Tile-local attachment reads for shadow factor + apply on TBDR GPUs (Steam Deck / mobile / integrated GPUs). | Standard `SHADER_READ_ONLY_OPTIMAL` transition. |
| **`VK_EXT_memory_budget`** | Live VRAM usage & budget telemetry through VMA for smart texture-pack eviction. | Fixed configurable byte budget (like OpenGL's `trim_pack_memory`). |
| **`VK_KHR_present_id` / `VK_KHR_present_wait`** & **`VK_EXT_present_mode_fifo_latest_ready`** | Accurate, low-latency frame pacing at any native frame rate without busy-wait spinning. | `MAILBOX` / `FIFO` / `IMMEDIATE` + `steady_clock` pacing. |
| **`VK_EXT_graphics_pipeline_library`** | Fast asynchronous pipeline linking if fallback blend variants are ever compiled on the fly. | Persistent on-disk `VkPipelineCache`. |
| **`VK_KHR_portability_enumeration` / `subset`** | Future-proof macOS / MoltenVK compatibility. | Standard enumeration on Linux/Windows. |

### 2.2 Third-Party Libraries & Cross-Compilation Strategy
All additions follow [`CONTRIBUTING.md`](CONTRIBUTING.md), [`THIRD_PARTY.md`](THIRD_PARTY.md), and our Linux Clang + Windows Clang-CL cross-compilation setup:

1. **`volk` (MIT License):** Meta-loader with `VK_NO_PROTOTYPES`. Initialized via SDL3:
   ```cpp
   SDL_Vulkan_LoadLibrary(nullptr);
   auto get_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
   volkInitializeCustom(get_proc);
   ```
   - **Zero link-time dependency on `vulkan-1.lib` or `libvulkan.so`** — works seamlessly in our Linux→Windows Clang-CL cross-compile container and lets the binary start cleanly (falling back to OpenGL/Software) on machines without a Vulkan driver.
2. **`Vulkan-Headers` (Apache-2.0):** Header-only pinned version (Vulkan 1.4 headers with `VK_API_VERSION_1_3` requested at runtime, querying 1.4 features if available).
3. **`VulkanMemoryAllocator` / VMA (MIT License):** Single header (`vk_mem_alloc.h`) for all `VkBuffer` and `VkImage` allocations, sub-allocation, defragmentation, and `VK_EXT_memory_budget` tracking.
4. **Precompiled SPIR-V Shaders:** Author shaders in GLSL 460 (`#version 460`, `GL_EXT_buffer_reference`, `GL_EXT_nonuniform_qualifier`) under `platforms/psp/frontend/vulkan/shaders/`, compiled offline/at build time via `glslc` / `glslangValidator` into embedded `constexpr uint32_t[]` headers (`vk_shaders_spv.hpp`). Zero runtime compiler dependency, zero startup shader-parse latency, and identical bytecode across Linux & Windows.

---

## 3. Architectural Refactor: Decouple Shared Frontend Logic First

Before implementing `VkBackend`, we should **not** duplicate 4,500+ lines of game-specific heuristics from `gl_backend.cpp`. Instead, extract the backend-agnostic logic into shared modules under `platforms/psp/frontend/`:

```text
platforms/psp/frontend/
├── gpu_common.hpp / .cpp         # GpuVertex, DrawKey, DrawSetup (backend-agnostic TextureHandle),
│                                 # Camera, Origin, TapeEntry, pixel packing/unpacking
├── hud_layout.hpp / .cpp         # size_hud(), window_row(), widescreen overlay_stretch & figure_draws
├── shadow_planner.hpp / .cpp     # zone detection, sun tables, caster classification, pair_player_pieces
├── texture_manager.hpp / .cpp    # pack lookup, hash tracking, background KTX2/PNG decode queue, HD text
├── gl_backend.hpp / .cpp         # Thin OpenGL 3.3 backend (~1,800 lines after extraction)
├── vk_backend.hpp / .cpp         # Modern Vulkan 1.3+ backend (entry point & gpu::Backend impl)
└── vulkan/
    ├── vk_context.hpp / .cpp     # volk, VkInstance, physical/logical device, queues, VMA, pipeline cache
    ├── vk_swapchain.hpp / .cpp   # SDL_Vulkan_CreateSurface, swapchain lifecycle, present mode & resize
    ├── vk_descriptors.hpp / .cpp # Global bindless texture array + immutable sampler cache
    ├── vk_buffers.hpp / .cpp     # Per-frame mapped ring buffers (vertices, BDA DrawParams, staging)
    ├── vk_targets.hpp / .cpp     # RenderTarget pool, layout tracker, RTT self-sampling, block transfers
    ├── vk_pipelines.hpp / .cpp   # Specialized SPIR-V pipelines, dynamic state 1/2/3, disk cache
    ├── vk_shadows.hpp / .cpp     # Device-local caster buffers + compute shadow factor/apply
    ├── vk_interpolate.hpp / .cpp # Decoupled presenter thread + GPU compute place_v2
    └── shaders/                  # GLSL 460 sources + generated SPIR-V headers
```

### Window & Backend Selection Wiring
- **`core/host/sdl_host.hpp` / `.cpp`:** Replace `bool opengl` with `enum class GraphicsApi { Software, OpenGL, Vulkan };`:
  - `OpenGL` → `SDL_WINDOW_OPENGL`
  - `Vulkan` → `SDL_WINDOW_VULKAN`
  - `Software` → SDL software renderer
- **`platforms/psp/frontend/psp_frontend.hpp` / `.cpp`:** Add backend selection to `Frontend::open(...)`. If `Vulkan` is requested and `make_vk_backend(...)` returns `nullptr` (missing driver or < Vulkan 1.3), log the exact reason and cleanly fall back to OpenGL (recreating the SDL window with `SDL_WINDOW_OPENGL`) or Software.
- **CLI & Launcher:**
  - CLI: `--backend opengl|vulkan|software` (keeping `--software` as an alias for `--backend software`; default remains `opengl` while experimental).
  - Launcher: `graphicsBackend` setting (`"opengl"` | `"vulkan"` | `"software"`, default `"opengl"`) in `launcher.cpp`, `cli.cpp` and `ui/game_settings.cpp`.

---

## 4. Vulkan-Native Paradigms (Why This Is Not a 1:1 OpenGL Port)

### 4.1 Bindless Texturing & Immutable Sampler Cache
- **Descriptor Set 0 (Global, bound once per command buffer):**
  - `binding = 0`: `VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE` array of **16,384 slots** (`PARTIALLY_BOUND | UPDATE_AFTER_BIND`). Every decoded PSP texture, texture-pack image, HD text atlas, render-target color/depth view, and shadow map is assigned a slot index (`uint32_t`). Slot 0 is a 1×1 opaque white fallback texture.
  - `binding = 1`: `VK_DESCRIPTOR_TYPE_SAMPLER` array of **immutable `VkSampler`s** pre-created at startup for all combinations of `(filter: nearest|linear, mipmap: none|linear, wrapS: repeat|clamp, wrapT: repeat|clamp, anisotropy: 1|2|4|8|16)`.
- **Result:** Zero `glTexParameteri` mutations, zero per-draw `vkCmdBindDescriptorSets`, and zero descriptor pool exhaustion. Slots are recycled via a lock-free/timeline-gated free list (a freed slot is only reused after the GPU timeline semaphore passes its last-used frame).

### 4.2 Buffer Device Address (BDA) + Ring-Buffered Streaming
- **Frames in Flight (`kFramesInFlight = 2`):** Each frame slice owns:
  1. **Command pool + primary command buffer** (reset with one `vkResetCommandPool` call per frame — zero per-command allocation).
  2. **Vertex ring buffer** (`VMA_MEMORY_USAGE_AUTO`, `HOST_ACCESS_SEQUENTIAL_WRITE_BIT | MAPPED_BIT`, e.g., 16 MB): `GpuVertex` data is `memcpy`'d directly into persistently mapped memory (ReBAR/host-visible VRAM on discrete GPUs, zero-copy unified memory on Steam Deck/APUs!).
  3. **Draw-Params ring buffer** (`DrawParams` SSBO, 64-byte aligned, accessed via `uint64_t draw_params_bda` in push constants): holds `uv_xform`, `tex_index`, `sampler_index`, `env_color`, `fog_color`, `alpha_ref_mask`, `zrange`, `target_size`, and packed flags.
  - A ring that fills up spills into overflow pages, freed after 256 unused resets. A slice names the buffer its offset is into, so bind `slice.buffer`, not the ring's.
- **Push Constants (≤ 128 bytes, guaranteed everywhere):**
  ```glsl
  layout(push_constant) uniform Push {
      uint64_t draw_params_addr; // BDA to DrawParams[]
      uint32_t draw_index;       // index into DrawParams[]
      uint32_t flags;
  } pc;
  ```
- **Batch Merging / Multi-Draw:** Because textures, samplers, and draw parameters are indexed by `draw_index`, consecutive PSP batches that share the same pipeline/scissor/target no longer need to flush or rebind anything — they can either issue back-to-back `vkCmdDraw` with only a 4-byte push-constant bump, or even merge into a single `vkCmdDrawIndirect` / `vkCmdDrawIndexedIndirect` (using `gl_DrawID` to index `DrawParams[]`)!

### 4.3 Specialized SPIR-V Pipelines + Dynamic State 3 + Persistent Cache
- **Problem in OpenGL:** `kDrawFragment` branches on `u_clear`, `u_tex_enable`, `u_tex_func` (5 modes), `u_tex_rgba`, `u_tex_double`, `u_fog_enable`, `u_alpha_func` (8 modes), and `u_zrange_enable` on every single pixel.
- **Vulkan Solution:**
  - Use **SPIR-V Specialization Constants** for the small set of hot fragment permutations (e.g., `CLEAR`, `TEX_ENABLE`, `TEX_FUNC`, `ALPHA_TEST`, `FOG`, `ZRANGE`) so the GPU compiles tight, branch-free fragment shaders.
  - Use **Dynamic State 1/2/3** (`vkCmdSetViewport`, `vkCmdSetScissor`, `vkCmdSetDepthTestEnable`, `vkCmdSetDepthWriteEnable`, `vkCmdSetDepthCompareOp`, `vkCmdSetColorBlendEnableEXT`, `vkCmdSetColorBlendEquationEXT`, `vkCmdSetColorWriteMaskEXT`) so PSP blend/depth/mask register changes **never** trigger pipeline switches or pipeline compilation!
  - Persist `VkPipelineCache` to `<data_dir>/cache/vk_pipeline_cache_<vendor>_<device>.bin` so every subsequent launch has **zero pipeline compilation stutter**.

### 4.4 Async Texture-Pack Streaming & Native BCn GPU Compression
- **Async Transfer Queue:** If the physical device exposes a dedicated transfer queue family (or secondary queue), decoded texture-pack images are staged and `vkCmdCopyBufferToImage` + mip-upload are submitted on the **transfer queue** with a timeline semaphore. The bindless descriptor slot is updated only once the transfer completes (showing the original PSP texture for 1–2 frames until ready — zero hitching when entering new zones!).
- **Native BC7 / BC3 / BC1 from KTX2:** [`texture_images.cpp`](platforms/psp/frontend/texture_images.cpp) already uses Basis Universal (`mhf_basisu`). Instead of transcoding KTX2 to uncompressed RGBA8 on the CPU, transcode directly to **`VK_FORMAT_BC7_UNORM_BLOCK`** (or `BC3`/`BC1` for alpha/opaque) when `textureCompressionBC` is supported (100% of desktop Linux/Windows GPUs).
  - **Impact:** **4×–6× less VRAM** for HD texture packs (e.g., a 2.6 GB KHD pack fits comfortably in ~500 MB VRAM), **4×–6× faster upload**, and faster GPU texture-cache hit rates!
- **VMA Budget-Aware Eviction:** Query `vmaGetHeapBudgets()` (`VK_EXT_memory_budget`) to evict LRU pack textures smoothly before hitting system-RAM spillover.

### 4.5 Explicit Render-Target Layout Tracker & Self-Sampling
- Every PSP framebuffer VRAM offset maps to a `VkRenderTarget` (upscaled `R8G8B8A8_UNORM` color + `D32_SFLOAT` depth, both with `SAMPLED_BIT | TRANSFER_SRC_BIT | TRANSFER_DST_BIT`).
- A lightweight **Layout Tracker** records each image's current `VkImageLayout`, last-writing stage/access, and emits minimal `vkCmdPipelineBarrier2` transitions only when an image changes role:
  - Drawing → `COLOR_ATTACHMENT_OPTIMAL` / `DEPTH_STENCIL_ATTACHMENT_OPTIMAL`
  - Render-to-texture read → `SHADER_READ_ONLY_OPTIMAL`
  - Self-sampling (PSP reading from the active render target) → `vkCmdCopyImage` to a transient copy image + barrier, cleanly isolated from the main pass.
  - Block transfers (`block_transfer`) → `vkCmdBlitImage` / `vkCmdCopyImage` with exact `TRANSFER_SRC` / `TRANSFER_DST` barriers.
  - VRAM readback (`copy_shown_to_vram` / `MHF_VK_READBACK=1`) → asynchronous `vkCmdCopyImageToBuffer` into a ring of host-cached staging buffers (no synchronous `glReadPixels` stall during normal play).

### 4.6 GPU Compute-Accelerated Projected Shadows
- **Device-Local Caster Buffers:** Static scenery shadow casters stay in device-local VRAM across flips (re-uploaded only when the zone/scenery changes), eliminating per-flip CPU→GPU geometry uploads.
- **Shadow Map Pass:** Dynamic rendering depth-only (+ `R8_UNORM` scenery-kind attachment) at 2048² / 4096² / 8192², with `vkCmdSetDepthBias` + alpha-tested cutout pipeline.
- **Compute Shadow Evaluation & Bilateral Upsample:**
  - Replace fullscreen fragment quads (`kShadowFactorFragment` and `kShadowApplyFragment`) with **Compute Shaders** (`8×8` workgroups, `vkCmdDispatch`):
    - Reads scene depth + shadow map + player shadow map directly from bindless descriptors.
    - Uses workgroup `shared` memory (LDS) for the 3×3 scenery blur and depth-aware bilateral upsample, cutting global memory texture fetches by ~5×!
    - Writes the final darkened scene directly via storage image (`imageLoad`/`imageStore`) or blends cleanly in a single pass.
    - On GPUs with an **async compute queue**, shadow map evaluation can overlap with 2D/UI preparation.

### 4.7 Decoupled Presentation Thread + GPU Compute `place_v2` Frame Interpolation
This directly solves the #1 performance ceiling of native frames above 30 fps:
- **Two-Thread Vulkan Pipeline:**
  1. **GE Thread:** Runs `Ge::run()`, records the 30 Hz game frame's raw draws + `DrawSummary` + `TapeEntry` into an immutable `FrameSnapshot`, runs `Matcher::match()`, uploads the snapshot's raw unclipped triangles and matched matrix pairs **once per 30 Hz game flip**, and hands the snapshot + timeline value to the Presenter thread. The GE thread **immediately** moves on to the next game frame — never waiting for intermediate 120/180 Hz subframes or vsync!
  2. **Presenter / Interpolation Thread:** Owns its own Vulkan `VkCommandPool` and wakes at the exact target display interval (60 / 120 / 180 Hz). For each intermediate phase `t ∈ (0, 1)`:
     - **Compute Pass (`vkCmdDispatch`):** Runs `place_v2.comp`, which reads the older/newer matched transforms (uploaded via BDA), computes rigid-arc / affine eye-space interpolation per draw, re-projects all raw triangles to screen space, and writes `GpuVertex` directly into a device-local vertex buffer.
     - **Graphics Pass (`vkCmdBeginRendering`):** Renders the interpolated 3D scene + shadows + 2D HUD + overlay + menu blur directly from that device-local vertex buffer and presents to the swapchain (`vkQueuePresentKHR`).
- **Impact:** Zero CPU `place_v2` vertex loops on native frames, zero CPU→GPU vertex re-uploads on intermediate frames, and zero GE-thread stalls from presentation!

### 4.8 Temporal Filter for Lighting Terms (`vkTemporalFilter`)
Reuses previous native frames for the noisy screen-space lighting terms: GTAO's ambient occlusion and contact shadows, and the SSGI bounce. It is **not** TAA: scene colour never accumulates, and the anti-aliasing modes stay Off / FXAA / SMAA or FSR4. It is no setting of its own: `settle_vk_mask` (`graphics_levels.hpp`) turns it on whenever AO, contact shadows, SSGI or the RT GI contact rays are on. (It was a switch until 2026-12-11; off restored the previous look exactly.)
- **Per-frame noise:** With the filter on, the GTAO and SSGI sample rotations step by the golden-ratio IGN offset on every lighting dispatch (`native_frame_counter_`), so each native frame adds new samples. Off, GTAO follows the 30 Hz game frame and SSGI stays still, as before. Fog jitter and heat shimmer keep game time.
- **Resolves** (`temporal_resolve.comp` at half res, `temporal_resolve_ssgi.comp` at quarter res; shared code in `temporal_common.glsl`): reproject each pixel into the previous native frame with `native_prev_from_curr_` and the previous projection (the same math as `motion_vectors.comp`), take a bilinear history sample that keeps only texels at the reprojected depth (6 %: disocclusion), clamp it to the current neighbourhood (3×3 min/max for AO/contact; mean ± σ for SSGI) and blend at `1/length`, down to 1/12 (AO) or 1/8 (SSGI). The bilateral denoise and the SSGI blur then read the accumulated result.
- **History:** `TemporalHistory` owns each ping-pong pair: half-res `RGBA16F` (ao, contact, length, eye depth) and quarter-res `RGBA32F` (bounce rgb; eye depth and length packed in alpha). Created on first use; recreated on a size change.
- **Restarts:** camera cuts and the first frame after non-native frames (no `native_prev_from_curr_`), area changes (`exposure_reset_`), the game's own frames (the guest lighting pipeline never gets a reprojection), and a toggle or size change.
- **Object motion:** when FSR or frame generation already draws the eye-space object motion target, the resolves add it, so moving hunters and monsters keep their own history, and SSGI restarts under blended draws (reactive mask). Otherwise the filter reprojects with the camera alone: the target would cost the 3D pass 0.34 ms.
- **Forest and Hills haze.** Areas 8 and 10 end the 3D scene with a blended haze layer. The material registry matches both texture and palette. Enhanced HDR draws of this haze (blend mode `0xA2`) retain the depth test and colour blend while leaving scene depth intact for lighting and reprojection. To check a replay, inspect the pre-HUD depth and `MHF_VK_DEBUG_MAT=1` during a camera pan. Trees, ground and hunter should remain distinct.
- **SSGI every frame:** the native path runs SSGI on every dispatch while the filter is on, instead of every other frame with a hold.
- **Cost** (jungle replay): the resolves add about 0.1 ms to the lighting passes.
- **Debug:** `MHF_VK_DEBUG_TEMPORAL=1` tints the AO history length in the composite: red = just restarted, green = full.

### 4.9 Soft and Far Sun Shadows ("Soft & far sun shadows", `vkSoftShadows`)
Extends the projected sun shadow map (`SunShadowMap`, `vkSunShadows`; hardware RT shadows replace it when on). On by default (High and Ultra presets). Off keeps one map and a fixed 4-tap filter.
- **Comparison sampler:** bindless sampler slot 64 (`BindlessDescriptors::kShadowCompareSampler`): `LESS_OR_EQUAL`, bilinear where `D16_UNORM` allows it, white border. All shadow-map taps are hardware PCF.
- **Contact hardening (PCSS)** in `lighting_composite.comp`: 8 `textureGather` taps find the mean blocker depth, the blocker-receiver gap sets the penumbra (1-12 texels), and 12 IGN-rotated Poisson taps filter over it. Shadows stay sharp where the caster touches the ground and soften with height.
- **Per-biome sun size** (`mist_motion.w`): Desert, Volcano 0.6; Snowy Peak, Pokke 0.8; Swamp, Forest and Hills, Great Forest 1.6; others 1.0; full rain widens any biome to 2.2.
- **Far cascade:** a second 2048² `D16` map from the same draws, about 116 m across (the near map covers 29 m). Both share the centre (snapped to the far texel, 4 near texels) and the light basis, so the far map's clip space is the near one's scaled: xy × 0.25, z → (z − 0.5) × 0.4 + 0.5 (`SunShadowMap::kFarXy`, `kFarZ`, hardcoded in `sun_shadow.vert` via a push-constant cascade index and in the shaders that sample it). The composite blends from the near map to 4 PCF taps on the far map across 0.8-0.9 of the near half-size. The far slot rides above the nearest-sampler byte of `shadow_info.y`.
- **Fog shafts:** `froxel_inject.comp` reads the near map inside its range and the far map beyond it.
- **Cost** (jungle replay, RT off): sun shadows as a whole add about 0.11 ms to the composite over sun shadows off; the far map adds 8 µs to the composite and 9 µs to the shadow pass, so the planned static-geometry cache was not needed.

### 4.10 Fog ("Volumetric fog", `vkVolumetricFog`; "High-quality fog (3D)", `vkFroxelFog`)
One fog medium drawn in up to three layers. `vkVolumetricFog` turns fog on; `vkFroxelFog` picks the quality. Both are on by default. The game's own PSP distance fog (in the scene draws) stays as the far seam.
- **One medium** (`shaders/fog_medium.glsl`): the base air density (`fog_air_density`, an exponential above the zone floor, 9.5 m scale height, driven by the vapour strength `env_time.z`) and its closed-form optical depth, the 3D fog banks, the self-lit colour and sun phase, the Swamp mist colours and shell shape, and one wind for every layer (`kFogWindDir`; 36 cm/s aloft, 40 cm/s at the ground).
- **3D volume, High quality** (`FroxelFog`, `froxel_inject.comp` + `froxel_integrate.comp`): 160×90×80 `RGBA16F` froxels, log slices from 0.7 m to 60 m (`shaders/froxel_grid.glsl` mirrors `kNearZ`/`kFarZ`/`kDepth`). The inject pass adds the air and banks, sun shafts through the shadow maps (near and far cascade) or RT shadows, and point-light glow, and reprojects the previous frame. It steps every other native frame and the composite samples it on every frame (`ext_slots.w` bit 32). Sky pixels sample it at 22 m, which keeps the sky's haze unchanged.
- **Analytic height fog** (`lighting_composite.comp` step 5): the same base air integrated in closed form along the view ray, lit by `fog_air_radiance` (no shadows). With High quality it covers only what lies beyond the 60 m grid, so distant terrain keeps getting hazier. With Low quality it covers the whole view and replaces the volume (no banks, shafts or light glow). It needs the fog on (`ext_slots.w` bit 2048) and a non-zero vapour strength.
- **Swamp ground mist** (`ground_mist.comp`, half res, both qualities): 2–20 front-to-back samples along the visible ray segment clipped to the local terrain-relative volume, with exponential attenuation per centimetre, fed by a 32 m 256² Navier-Stokes fluid that follows the hunter (`fluid_*.comp`: advection, vorticity, 12 Jacobi iterations, projection; actor wakes part it). The sim relaxes to a resting field (`shaders/mist_ambient.glsl`) that drifts with the ground wind and slowly changes shape. `mist_ambient_bake.comp` bakes that field once per fluid step into a 512² `R16F` map, 96 m across, and samples outside the sim box read it, so the box edge doesn't show as the hunter walks. Per-zone heights and densities come from the host (`shadow_zone_mist_profiles`: Swamp areas 4-6, resting 70-75 cm, surge 105-115 cm). Density fades near the camera and towards the top of the volume. Above 30% opacity a smooth curve keeps the ground layer below 44% and scales its premultiplied radiance proportionally. The fluid runs whenever fog is on, with or without the 3D volume. Mist reads volumetric visibility from the raw RT shadow alpha via `rt_gi.w`. The filtered surface shadow in `shadow_info.z` stores eye depth in alpha.
- **Swamp weather:** the fog surge (`white_surge`, `translucent_fog_signal`, `ground_mist_weather`) is unchanged. MHFU's Swamp rains only by day: at night (dark PSP fog colour) no rain is drawn, and the stage's weather state instead thickens the fog ×1.45 and raises the resting mist halfway to its surge height. Outdoor night fog keeps the biome's day fog colour instead of the game's near-black one.
- **Moonlit areas:** an area with its own night sun (a `night:` entry in `shadow_zone_suns`; in the Swamp only area 8) is moonlit. Its fog colour is dimmed to the geometric mean of the day colour and the game's night fog; its key, rim and sky fill drop to 60% and its shadow tint to 75%; the composite grades it 0.8× before the tonemap with a stronger S-curve (`tex_slots.w` = 1); and the game's screen-wide camera-facing haze sheets (≤ 12 vertices, blended, no depth write, covering the screen) are drawn at half alpha. The sheets follow the fog toggle and the last lit frame's area (`lit_moonlit_`). Other night areas are unchanged.
- **Composite order:** analytic fog, then ground mist, then the 3D volume (`col = col × T + L`).
- **Cost** (Swamp replay, composite includes the mist and the analytic fog; froxel includes the fluid):

  | | Composite p50 / p90 | Froxel + fluid p50 / p90 |
  |---|---|---|
  | High | 0.72 / 1.03 ms | 0.42 / 0.57 ms (every other frame) |
  | Low | 0.62 / 0.90 ms | fluid only, p90 0.11 ms |
  | Off | 0.57 / 0.64 ms | none |

  The 2D quarter-res fallback (`volumetric_fog.comp`) was removed: Low quality is the analytic fog plus the mist.

### 4.11 Colour Grading ("Biome colour grading", `vkColorGrading`)
One colour grade per biome, plus weather overlays, applied by the composite after the tone curve, in sRGB (step 9b, after the vibrance and S-curve, before the vignette). On by default and in every preset; off restores the previous image exactly.
- **Grade table** (`vk_grading.cpp`, `grade_table()`): one `GradeParams` per `BiomeKind` (lift, gamma, gain, saturation, contrast around sRGB 0.46, and shadow/highlight split toning), then four overlay rows: rain (storms are rain at a higher weight), blizzard, sandstorm and the Swamp fog surge. The grades are subtle and lean the way each biome's mood already does (`kBiomePresets`): warmer highlights for Jungle, Desert, Volcano and Pokke, cooler shadows for snow, ice and caves, a more muted Fortress, and a faint green murk for Swamp at full saturation. `kGradeStrength` (2) scales every departure from identity: at 1 the grades moved colours by 1-3/255 and could not be seen; at 3 they began to read as a filter.
- **LUTs:** the table is baked once into 32³ LUTs in one `RGBA16F` 2D atlas, 1024 × (32 × 20), 4 MB, in the bindless textures: LUT `row` is the strip at y = row × 32 with its blue slices side by side. The composite reads it with two bilinear fetches (`grade_lut()`), so trilinear without a 3D texture. Half floats, because 8-bit texels moved an identity grade by up to 1/255. The grade is added as a correction (`col += graded − clamp(col)`), so values outside 0..1 keep their excess.
- **Blending** (`GradeBlend`, unit-tested in `test_grading.cpp`): each game frame the current biome's row fades in at the biome mood's rate (0.16 per frame, about 0.5 s), and turning back mid-fade continues from the same mix. The overlay row fades toward the weather's intensity (`resolve_active_weather`), or toward the Swamp surge's response when that is stronger; a new overlay waits for the old one to fade out. `grade_info` carries the atlas slot, rows A and B with B's weight, and the overlay row with its weight. The emulator-path pipeline renders only now and then, so after a gap of more than two frames it takes the target as it is.
- **User LUTs:** `<data>/grading/<row>.cube` (Adobe 3D `.cube`, size 2-65, domain 0..1, applied to the tone-mapped sRGB image) replaces that row's grade, resampled to 32³. Row names are the `BiomeKind` in snake_case (`default_outdoor`, `pokke_village`, `snowy_peak`, `ice_cave`, `cozy_indoor`, `dark_cave`, `desert`, `desert_sandstorm`, `forest_hills`, `great_forest`, `jungle`, `swamp`, `volcano`, `tower`, `fortress_siege`, `arena`) plus `weather_rain`, `weather_blizzard`, `weather_sandstorm`, `weather_fog_surge`. `<data>` is the launcher's data folder (`MHF_DATA_DIR`, else `~/.local/share/MHForever` or `%APPDATA%\MHForever`). Each file is logged as `[vk][grading] using …` or `ignored …`; files are read once, at startup.
- **Not done, on purpose:** an AgX tone-curve option. This game's textures put white snow, sky and paper near linear 1.0; with mid-grey matched, AgX shows them at 0.80 instead of 0.94, and today's curve already keeps hues in highlights. The auto-exposure was left as it is: it is clamped to 0.94-1.06, so it cannot fight the grades.
- **Cost** (jungle replay): none measurable; the composite's median stays at 0.90 ms with grading on or off.

### 4.12 Ray-Traced Probe GI ("Ray-traced global illumination", `vkRtGi`)
DDGI-style irradiance probes traced with inline ray queries against the RT shadows' TLAS. They redistribute the game's baked ambient light: darker in corners, under roofs and in overhangs, brighter and tinted beside sunlit or coloured surfaces, the game's point lights and lava. Only in the Ultra preset, and only with `vkRayTracing` on (it reuses its TLAS and trace pass). Off restores the previous image exactly.
- **Scene:** the static zone BLAS (accumulated chunks in the trace's world, `static_to_trace`) carries one sRGB albedo per triangle: texture mean × vertex-colour hue at 0.6, as RTX Remix does. Alpha 0x40 marks lava (`MaterialClass::Lava`), which glows at 5× its albedo. The static instance has mask `kRtMaskStatic`, which shadow rays leave out, so RT shadows see what they always did. GI rays use 0xFF and also hit characters, at a grey albedo of 0.45.
- **Grid** (`rt_gi_common.glsl`): 24×8×24 probes 2.5 m apart, centred on the camera. World cell c lives in slot c mod dims, so a probe keeps its slot while the grid scrolls. Each slot's state holds its cell, the zone epoch (`reset_zone_cache` bumps it), a relocation offset and flags. Per probe: 6×6 octahedral irradiance texels (RGB half) and 8×8 distance moments (mean, mean²).
- **Update** (`rt_gi_probes.comp`, one 64-thread wave32 group per probe, 1/6 of the probes per frame, `MHF_VK_GI_DIV` 1-16): 64 rays from a randomly rotated spherical Fibonacci set. A hit is shaded as albedo × (sun with a shadow ray + one point light picked by its contribution, with a shadow ray + the probe on the hit's lit side). The last term adds a bounce per update. Hysteresis is 0.95. Classification ignores characters. A probe whose downward rays mostly escape is under the terrain: it steps up through the ground if that stays within its cell, else it switches off. A probe whose rays nearly all stop within half a cell is inside a solid and switches off. Probes keep 0.3 cells from surfaces. A probe that moves is stale and is not sampled until its next update. PSP geometry is single-sided and wound either way, so DDGI's backface test cannot be used.
- **Reference** (`rt_gi_reduce.comp`): one group averages the irradiance toward up, down and the horizon of the probes updated this frame that light surfaces (on, fresh, something within 1.5 cells). It blends that into `GiAvgBuf` at 0.97. Reading every probe each frame from one group cost 0.5 ms.
- **Per pixel** (`rt_shadows.comp`, half res): the 8 surrounding probes are sampled with DDGI's self-shadow bias, a facing weight and Chebyshev visibility (cubed, floor 0.05, crush below 0.2). The ratio to the reference keeps 85 % of its colour and is clamped to 0.35-2.2. It is written / 2.5 into a second RGBA8 output (set 1 binding 2), with a weight = coverage × strength 0.8 that fades over the grid's outer two cells.
- **Contact rays** (`vkRtGiContact`, part of Ambient & bounce light: Ultra with the probes): the probes are 2.5 m apart and cannot see a wall, ledge or monster right beside a surface. Half the 8×8 tiles of the half-res pass (a checkerboard that swaps every frame: whole tiles, since a wave runs as long as its slowest lane) also trace one cosine-weighted ray per pixel, up to 2 m and rotated every frame. A hit is shaded like a probe ray's hit (`rt_gi_trace.glsl`, shared with the probe update); a miss keeps the probes' light, which stands for everything further away. The pixel's ratio is then formed as above. A static hit on a surface lying parallel to the pixel's within 25 cm counts as a miss: PSP scenes stack thin cards on the ground (the patch under a campfire, decals), and a ray starting under one sees its unlit underside, a dark square. `temporal_resolve_gi.comp` (half res, RGBA32F ping-pong) averages each traced texel with the traced texels in its 3×3 on the same surface (eye depth within 3 %), then over up to 24 frames: reprojected, with a 2 % depth reject (the AO resolve's 6 % let a hunter's light trail over the ground behind it), clipped to that neighbourhood's mean ± one standard deviation, restarted under fire. Untraced tiles keep their history. The composite then reads the resolved factor (`rt_gi.y = 1`).
- **Composite** (`rt_gi` slot): `col_lin *= mix(1, factor, weight × (1 − 0.5 × sun part))` after AO and shadows, so it scales the ambient share of the lighting. Water, fire, lava and weather/haze cards are skipped, as with AO.
- **Debug:** `MHF_VK_DEBUG_RTALBEDO=1` shows the per-triangle albedo. `MHF_VK_DEBUG_RTGI=1` shows the probe irradiance, `=2` the factor (grey 0.4 = unchanged) and `=3` probe states (green lights surfaces, blue open air, red off, yellow stale). Magenta means no probe covers the pixel. `=4` shows the factor as the composite reads it, after the contact rays' resolve. With `MHF_TRACE=passes,lighting`, `[vk][native-gpu-rt]` logs `rt_shadows_us`, `rt_gi_us` and `gi_lights`.
- **Cost** (jungle replay, Radeon 890M): the probe update is 0.22 ms p50 (0.72 p99). The trace pass goes from 0.74 to 1.0 ms. Post totals 4.21 vs 3.64 ms, about 110 vs 121 fps. The probe shader must not index a local copy of `RtGiParams`: its light array then went to scratch memory and the update cost 0.69 ms. Contact rays (same replay, texture pack): the trace pass goes from 1.29 to 1.62 ms and the resolve adds about 0.26 ms, 100.4 vs 106.9 fps. A per-pixel checkerboard saved almost nothing (1.83 ms).
- **Not done:** the grid reaches about 30 m and has no cascades, so far terrain keeps the game's ambient. Emissive crystals have no material class. The point lights are the game's VFX lights (fire, elemental hits); no replay tape has one, so that path is verified only by play.

---

### 4.13 Material audit

Use enhanced lighting and a configured texture pack for texture identification. These developer
views apply to keyed 3D batches. They do not install materials or override water, shadow, weather
or lighting decisions. Leave the environment variables unset for normal play.

- `MHF_VK_DEBUG_MAT=1` shows the existing composited material attachment.
- `MHF_VK_DEBUG_MAT=proposed` tints keyed draws by class, with gray for unknown.
- `MHF_VK_DEBUG_MAT=difference` tints only proposed additions.
- `MHF_VK_DEBUG_MAT=confidence` shows current registry matches in green (A), observed
  candidates in cyan (B), visual candidates in yellow (C), uncertain candidates in orange
  (D) and unassigned keys in red (E). Grades B through D come from the supplied file.
- `MHF_VK_DEBUG_MAT=unknown` highlights unresolved live keys in pink.

Supply `MHF_VK_MAT_CANDIDATES=/absolute/path/audit_candidates.txt` for proposal views.
Each whitespace-separated record contains a hexadecimal data hash, decimal MaterialClass
ID (1–15) and grade (B, C or D). For example, `deadbeef 7 C` proposes foliage.
Duplicate hashes or invalid records invalidate the file. The file is local to the audit.
A proposal applies to every palette and zone where the actual registry left the key unknown.
Check each palette and stage before promoting a hash. The draw tints precede post-processing
and follow the normal blend and visibility rules. Suppressed weather may appear only in logs.

Set `MHF_VK_DUMP_MAT_KEYS=1` for first observations and shutdown totals. The context includes
native stage, zone, data and palette, size, format, draw flags and material pair. The flags
in `[mat-count]` encode blending, alpha test, depth writes, skinning and pack replacement
in bits 0 through 4. Counts cover guest batches before filtering and distinct guest frames,
excluding native replays. Preserve the log before relaunching.

#### Resume a mapping session

The local Freedom Unite inventory lives in `../NOTES/texture-inventory`.
Keep its images, extraction products, logs and per-game evidence outside Git.
Use these files to resume a review without rebuilding the entire inventory.

| File in the inventory | Purpose |
|---|---|
| `REPORT.md`, `AUDIT.md` | Pack coverage, visual review and ambiguous texture sheets |
| `JOIN.md` | How original textures, model materials and regional pack keys relate |
| `RUNTIME_AUDIT.md` | Historical runs and the original proposal generation procedure |
| `HAZE_DEPTH_AUDIT.md` | Example of a palette-sensitive rendering fix |
| `tools/review_originals.py`, `tools/make_proposal.py`, `tools/audit_candidates.py` | Original offline pipeline. Run on a working copy because it rewrites evidence files. |
| `audit_candidates.csv`, `review_holds.csv` | Reviewed hypotheses and exclusions for the current preview |

From the repository root, create a private working directory and generate a
preview using the current `MaterialClass` values.

```sh
inventory=../NOTES/texture-inventory
work=$(mktemp -d)
python3 games/mhfu/tools/material_audit.py "$inventory" > "$work/preview.txt"
```

If generation succeeds, set the following variables in the shell that starts
the game. Use a known area and exit normally so the shutdown counts are written.

```sh
export MHF_VK_MAT_CANDIDATES="$work/preview.txt"
export MHF_VK_DEBUG_MAT=difference
export MHF_VK_DUMP_MAT_KEYS=1
```

After the run, substitute the actual game log path below.

```sh
unset MHF_VK_MAT_CANDIDATES MHF_VK_DEBUG_MAT MHF_VK_DUMP_MAT_KEYS
python3 games/mhfu/tools/material_audit.py "$inventory" --report /path/to/game.log > "$work/contexts.csv"
```

Compare `mat` (current class), `proposed` (preview after registry precedence)
and `inventory_class_id` (historical hypothesis). A held key remains in the
report for review and stays out of the preview. Examine each stage, palette
and draw state separately. The original inventory uses EU keys. Verify
regional aliases and compare an untinted frame before editing
[the registry](games/mhfu/host/material_hashes.inc). A runtime match proves
the texture was drawn. It cannot establish the surface type by itself.

## 5. Phased Implementation Roadmap & Verification Gates

| Phase | Deliverables | Verification Gate |
| :--- | :--- | :--- |
| **Phase 0: Shared Refactor & Wiring** | Extract `gpu_common`, `hud_layout`, `shadow_planner`, `texture_manager` from `gl_backend.cpp`. Add `GraphicsApi` enum to `sdl_host` & `psp_frontend`. Add `--backend` CLI flag and `graphicsBackend` launcher setting (default `opengl`). | All existing `ctest` tests pass; OpenGL output & FPS are 100% unchanged; clean `check_repo_content.py`. |
| **Phase 1: Vulkan 1.3 Bootstrap & Present** | Vendor/fetch `volk`, `Vulkan-Headers`, `VMA`. Add SPIR-V shader build pipeline. Implement `vk_context`, `vk_swapchain`, `vk_descriptors`, `vk_buffers`. Render CPU framebuffers (boot screens, PSMF movies) + dialog/menu overlays + clean fallback to OpenGL if Vulkan 1.3 is unavailable. | Game boots to title screen & plays intro video on Linux (Bazzite) & Windows cross-build with zero Vulkan Validation Layer errors. |
| **Phase 2: Core GE 3D/2D Renderer** | Dynamic rendering to upscaled `VkRenderTarget`s (1×–10×), BDA `DrawParams`, bindless texture array + immutable samplers, specialized SPIR-V GE pipelines + dynamic state 1/2/3 + disk `VkPipelineCache`, RTT self-sampling barriers, block transfers, `MHF_VK_READBACK=1`. | Full MHFU gameplay (village + hunting quests) renders identically to OpenGL; `homebrew/getest` pixel-verified; zero validation errors. |
| **Phase 3: Texture Packs, HUD, Widescreen & Blur** | Dedicated async transfer queue for texture-pack streaming, native BC7/BC3 KTX2 uploads via BasisU, VMA `VK_EXT_memory_budget` eviction, HD text, HUD scaling, widescreen, 2-pass menu blur. | KHD 1.3 texture pack loads with zero zone-entry stutter and ~4× lower VRAM usage than OpenGL; live scale/widescreen/HUD toggles work cleanly. |
| **Phase 4: Compute Projected Shadows** | Device-local shadow caster buffers, shadow map pass (2048/4096/8192), compute `shadow_factor.comp` + LDS-cached `shadow_apply.comp`, sun-facing pass, cave/zone transitions. | Visual parity with OpenGL shadows across Pokke Village, Snowy Mountains, Desert, and caves; measurable GPU frame-time reduction at 4× + High shadows. |
| **Phase 5: Decoupled Presenter & GPU Compute Interpolation** | Separate Presenter thread with its own command pool & timeline sync; `place_v2.comp` compute shader for GPU-side vertex re-projection; `MAILBOX` / `FIFO_LATEST_READY` pacing; frame dump support. | Steady 120 / 180 FPS in Pokke Village and quests at 4× resolution with shadows enabled; GE thread decoupled from presentation. |

---

## 6. Key Risks & Mitigations

1. **Driver quirks with `VK_EXT_extended_dynamic_state3`:** Some older drivers don't expose all EDS3 blend features. **Mitigation:** Query `dynamicRendering` (mandatory 1.3) and treat EDS3 as an accelerator with a clean hashed-pipeline fallback backed by `VkPipelineCache`.
2. **Thread safety on `vkQueueSubmit` / `LiveSettings`:** The GE thread and Presenter thread may both submit to the graphics queue on single-queue GPUs. **Mitigation:** Wrap `vkQueueSubmit2` / `vkQueuePresentKHR` behind a lightweight per-queue mutex (sub-microsecond lock) while keeping all command buffer recording lock-free on separate per-thread `VkCommandPool`s.
3. **Cross-compiling Windows releases without a Windows Vulkan SDK:** **Mitigation:** `volk` + `Vulkan-Headers` + `VMA` are 100% header/C source and require **zero** `vulkan-1.lib` import library; `SDL3` dynamically loads `vulkan-1.dll` on Windows at runtime.
4. **Validation & Regression Parity:** **Mitigation:** Support `MHF_VK_VALIDATION=1` in dev builds to enable `VK_LAYER_KHRONOS_validation` + GPU-assisted validation, and `MHF_VK_READBACK=1` for automated pixel comparisons against the software renderer and OpenGL backend.
