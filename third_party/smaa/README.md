# SMAA

`SMAA.hlsl`, `AreaTex.h` and `SearchTex.h` of the SMAA reference implementation (https://github.com/iryoku/smaa, master), with its `LICENSE` (MIT).
The files are unmodified apart from line endings (CRLF to LF) and `SMAA.hlsl` re-encoded from Latin-1 to UTF-8. The
Vulkan backend's `smaa_*.comp` shaders include `SMAA.hlsl` through `SMAA_CUSTOM_SL`, and `vk_lighting.cpp` uploads the
two lookup textures.
