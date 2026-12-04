# ffx-vk-linux (MIT, NOTICE.md): the library only, built into <build>/plugins/fsr where the game looks for it. Upstream's
# own CMakeLists also builds its probes and tests; MHForever needs neither. Set by cmake/fsr_plugins.cmake: MHF_FSR_VK_XML
# (the Vulkan registry the thunks are generated from), MHF_FSR_SPIRV_TOOLS, MHF_FSR_SPIRV_HEADERS, MHF_FSR_PLUGIN_DIR.
add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/vk_thunks.inc
    COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_vk_thunks.py ${MHF_FSR_VK_XML} ${CMAKE_CURRENT_BINARY_DIR}/vk_thunks.inc
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_vk_thunks.py ${MHF_FSR_VK_XML}
    COMMENT "ffx-vk-linux: Vulkan thunks from vk.xml")

add_library(ffx_vk_linux SHARED
    src/pe.cpp src/teb.cpp src/win32.cpp src/win32_runtime.cpp src/win32_security.cpp src/win32_services.cpp
    src/adapter.cpp src/spirv_images.cpp src/vk_thunks.cpp src/ffxvk.cpp src/ngxvk.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/vk_thunks.inc)
target_include_directories(ffx_vk_linux PRIVATE include third_party/ffx/api/include third_party/ffx/upscalers/include src
                           ${CMAKE_CURRENT_BINARY_DIR} ${MHF_FSR_SPIRV_HEADERS} ${vulkan_headers_SOURCE_DIR}/include)
target_link_libraries(ffx_vk_linux PRIVATE ${CMAKE_DL_LIBS} pthread OpenSSL::Crypto ${MHF_FSR_SPIRV_TOOLS}
                      PkgConfig::MHF_FSR_DRM)
# (SPIR-V Tools is linked in whole when a static library is found: few PCs have its shared one)
target_link_options(ffx_vk_linux PRIVATE -Wl,--exclude-libs,ALL -Wl,-z,defs)
set_target_properties(ffx_vk_linux PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_VISIBILITY_PRESET hidden
                      LIBRARY_OUTPUT_DIRECTORY ${MHF_FSR_PLUGIN_DIR})
target_compile_options(ffx_vk_linux PRIVATE -w) # third-party code: its warnings are upstream's
