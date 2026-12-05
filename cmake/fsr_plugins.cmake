# The upscalers' plugin folder, <build>/plugins/fsr (plugins/fsr beside the game in a release): on Linux, the bridge
# that runs HelixSR's DLSS and FSR4 DLLs there (third_party/ffx_vk_linux, MIT). HelixSR's DLLs are never here: the
# player's PC installs those (scripts/helixsr/install-helixsr.sh). Without the bridge the game runs without upscaling.
include_guard(GLOBAL)

option(MHF_FSR_PLUGINS "Build the plugins/fsr folder (the Linux bridge to HelixSR's upscalers)" ON)
set(MHF_FSR_PLUGIN_DIR "${CMAKE_BINARY_DIR}/plugins/fsr")

function(mhf_fsr_plugins)
    if(NOT MHF_FSR_PLUGINS OR NOT MHF_WITH_SDL OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64"
       OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR MHF_SANITIZE) # (a sanitized shared library can't be loaded)
        return()
    endif()

    # The bridge: OpenSSL's libcrypto (its DLL signature checks), libdrm (which AMD GPU), SPIR-V Tools (static when the
    # system has it: shared, few PCs have it) and SPIR-V's headers.
    find_package(Python3 COMPONENTS Interpreter)
    find_package(OpenSSL COMPONENTS Crypto)
    find_package(PkgConfig)
    if(PkgConfig_FOUND)
        pkg_check_modules(MHF_FSR_DRM IMPORTED_TARGET libdrm libdrm_amdgpu)
    endif()
    find_library(MHF_FSR_SPIRV_TOOLS NAMES libSPIRV-Tools.a SPIRV-Tools)
    find_path(MHF_FSR_SPIRV_HEADERS spirv/unified1/spirv.hpp11)
    set(vk_xml "${vulkan_headers_SOURCE_DIR}/registry/vk.xml")
    if(NOT Python3_FOUND OR NOT OPENSSL_CRYPTO_LIBRARY OR NOT MHF_FSR_DRM_FOUND OR NOT MHF_FSR_SPIRV_TOOLS
       OR NOT MHF_FSR_SPIRV_HEADERS OR NOT EXISTS "${vk_xml}")
        message(WARNING "mhf: the FSR bridge (libffx_vk_linux.so) needs Python 3, OpenSSL, libdrm(_amdgpu), SPIR-V "
                        "Tools and SPIR-V Headers - not built, the game runs without upscaling")
        return()
    endif()
    set(MHF_FSR_VK_XML "${vk_xml}")
    add_subdirectory(${PROJECT_SOURCE_DIR}/third_party/ffx_vk_linux ${CMAKE_BINARY_DIR}/third_party/ffx_vk_linux)
endfunction()
