# ffx-vk-linux

https://github.com/DuIslingr/ffx-vk-linux (MIT, `LICENSE`, Copyright (c) 2026 DuIslingr), at `e1d5a41`, with
MHForever's changes. Builds `libffx_vk_linux.so`, which runs Windows Vulkan upscaler DLLs in the Linux game:
AMD's FidelityFX SDK DLLs (FSR 3.1.6 and FSR 4.1.2) and, when the player installed them, HelixSR's (HLX DLSS, HLX FSR 4).

Kept: `LICENSE`, `README.md` (upstream's), `include/`, `src/`, `third_party/ffx/` (AMD's MIT API headers),
`tools/gen_vk_thunks.py`. Not kept: upstream's probes, tests and docs. `CMakeLists.txt` is MHForever's (the library only).

MHForever's changes (2026-12):
- `include/ngx_vk_linux.h`, `src/ngxvk.cpp`: NGX's Vulkan API from an NGX DLL (HelixSR's `helixsr.dll`). The
  declarations are written here from what crosses the call; no NVIDIA header or file is included or derived.
- `src/win32_services.{h,cpp}`, `src/win32.cpp`, `src/win32_runtime.cpp`: the KERNEL32, msvcrt and system services
  `helixsr.dll` imports (module resources, INI files, TLS, a stand-in `_iob` for MinGW's stdio, `_wfopen`, ...).
- `src/ffxvk.cpp`, `include/ffx_vk_linux.h`: `ffxvkLoadUpscaler` / `ffxvkUseUpscaler`, a second upscaler DLL loaded by
  path (HLX FSR 4) beside AMD's.

No AMD, NVIDIA or HelixSR binaries are stored here.
