# The native launcher's screen-reader support: AccessKit (MIT/Apache-2.0) through its C bindings, accesskit-c. Its
# release archive carries prebuilt static libraries for every platform (it is written in Rust; this needs no Rust
# toolchain). It maps our tree of controls to UI Automation on Windows and AT-SPI on Linux.
# Defines `mhf_accesskit` (an imported static library with its header), or nothing on a platform without one.
include_guard(GLOBAL)
include(FetchContent)
include(${CMAKE_CURRENT_LIST_DIR}/download.cmake)

set(_ak_version 0.24.0)
set(_ak_sha256 648da01c966ad94aef91d15b3af3ffb1f988c137368608b441e3ca4e949cc186)
set(_ak_archive "${CMAKE_BINARY_DIR}/_deps/downloads/accesskit-c-${_ak_version}.zip")
if(NOT FETCHCONTENT_SOURCE_DIR_ACCESSKIT AND NOT FETCHCONTENT_FULLY_DISCONNECTED)
    mhf_download("https://github.com/AccessKit/accesskit-c/releases/download/${_ak_version}/accesskit-c-${_ak_version}.zip"
        "${_ak_archive}" "${_ak_sha256}" _ak_problem)
    if(_ak_problem)
        message(FATAL_ERROR "mhf: ${_ak_problem}")
    endif()
endif()
FetchContent_Declare(accesskit URL "${_ak_archive}" URL_HASH SHA256=${_ak_sha256} DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_SUBDIR no-build) # only unpacked: its own CMakeLists builds from source with cargo
FetchContent_MakeAvailable(accesskit)
FetchContent_GetProperties(accesskit SOURCE_DIR _ak_dir)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64)$")
    if(WIN32 AND NOT MINGW)
        set(_ak_lib "${_ak_dir}/lib/windows/x86_64/msvc/static/accesskit.lib")
        # synchronization: WaitOnAddress and WakeByAddress*, which Rust's std locks use.
        set(_ak_links bcrypt ntdll propsys runtimeobject synchronization uiautomationcore userenv ws2_32)
    elseif(UNIX AND NOT APPLE)
        set(_ak_lib "${_ak_dir}/lib/linux/x86_64/static/libaccesskit.a")
        set(_ak_links m ${CMAKE_DL_LIBS} Threads::Threads)
    endif()
endif()
if(_ak_lib)
    find_package(Threads REQUIRED)
    add_library(mhf_accesskit STATIC IMPORTED GLOBAL)
    set_target_properties(mhf_accesskit PROPERTIES IMPORTED_LOCATION "${_ak_lib}")
    target_include_directories(mhf_accesskit SYSTEM INTERFACE "${_ak_dir}/include")
    target_link_libraries(mhf_accesskit INTERFACE ${_ak_links})
else()
    message(STATUS "mhf: no prebuilt AccessKit for this platform: the launcher has no screen-reader support")
endif()
