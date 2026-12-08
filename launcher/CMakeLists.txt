# The launcher: the player-facing hub (docs/07-launcher-ux.md). A native host (native/) shows the web UI (ui/) in the
# system web view and does the real work: identifying the player's copy, settings, launching the game, play time.

include(${PROJECT_SOURCE_DIR}/cmake/webview.cmake)
include(${PROJECT_SOURCE_DIR}/cmake/friends.cmake)
include(${PROJECT_SOURCE_DIR}/cmake/accesskit.cmake)
include(GNUInstallDirs)

# ------------------------------------------------------------------ UI bundle (one self-contained HTML file)
set(MHF_LAUNCHER_UI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/ui)
set(_ui_html ${MHF_LAUNCHER_UI_DIR}/dist/index.html)
file(GLOB_RECURSE _ui_sources CONFIGURE_DEPENDS ${MHF_LAUNCHER_UI_DIR}/src/*)
find_program(MHF_NPM NAMES npm npm.cmd)
if(MHF_NPM)
    add_custom_command(
        OUTPUT ${_ui_html}
        COMMAND ${MHF_NPM} ci --no-audit --no-fund
        COMMAND ${MHF_NPM} run build
        WORKING_DIRECTORY ${MHF_LAUNCHER_UI_DIR}
        DEPENDS ${_ui_sources} ${MHF_LAUNCHER_UI_DIR}/package.json ${MHF_LAUNCHER_UI_DIR}/package-lock.json
                ${MHF_LAUNCHER_UI_DIR}/index.html ${MHF_LAUNCHER_UI_DIR}/vite.config.ts
        COMMENT "Building the launcher UI (npm)"
        VERBATIM)
elseif(NOT EXISTS ${_ui_html})
    message(FATAL_ERROR "The launcher UI needs Node.js/npm to build (or a prebuilt ${_ui_html}).")
endif()
set(_ui_cpp ${CMAKE_CURRENT_BINARY_DIR}/ui_bundle.cpp)
add_custom_command(
    OUTPUT ${_ui_cpp}
    COMMAND ${CMAKE_COMMAND} -DINPUT=${_ui_html} -DOUTPUT=${_ui_cpp} -P ${CMAKE_CURRENT_SOURCE_DIR}/embed.cmake
    DEPENDS ${_ui_html} ${CMAKE_CURRENT_SOURCE_DIR}/embed.cmake
    COMMENT "Embedding the launcher UI"
    VERBATIM)

# Linux: embed the application icon so the window and the task bar show it without installing any file next to the program.
set(_icon_cpp "")
if(UNIX)
    set(_icon_png ${PROJECT_SOURCE_DIR}/assets/branding/icon-256.png)
    set(_icon_cpp ${CMAKE_CURRENT_BINARY_DIR}/app_icon.cpp)
    add_custom_command(
        OUTPUT ${_icon_cpp}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${_icon_png} -DOUTPUT=${_icon_cpp} -DSYMBOL=kAppIconPng
                "-DCOMMENT=assets/branding/icon-256.png" -P ${CMAKE_CURRENT_SOURCE_DIR}/embed.cmake
        DEPENDS ${_icon_png} ${CMAKE_CURRENT_SOURCE_DIR}/embed.cmake
        COMMENT "Embedding the application icon"
        VERBATIM)
endif()

# ------------------------------------------------------------------ game catalog (from games/*/game.toml and regions)
# Identification data only (disc ids, dump sizes and SHA-1 hashes), which the legal rules allow (see CONTRIBUTING.md).
set(_catalog ${CMAKE_CURRENT_BINARY_DIR}/catalog.inc)
set(_catalog_text "")
foreach(game IN LISTS MHF_GAMES)
    set(_game_dir ${PROJECT_SOURCE_DIR}/games/${game})
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_game_dir}/game.toml)
    file(STRINGS ${_game_dir}/game.toml _lines REGEX "^short_title")
    string(REGEX REPLACE "^short_title *= *\"([^\"]*)\".*" "\\1" _title "${_lines}")
    file(GLOB _regions LIST_DIRECTORIES true ${_game_dir}/regions/*)
    foreach(region_dir IN LISTS _regions)
        if(NOT EXISTS ${region_dir}/region.toml)
            continue()
        endif()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${region_dir}/region.toml)
        file(STRINGS ${region_dir}/region.toml _lines)
        set(_section "")
        set(_disc "")
        set(_version "")
        set(_market "")
        set(_status "")
        set(_dumps "")
        set(_dump_size "")
        set(_exe_size "0")
        set(_exe_sha1 "")
        set(_enc_size "0")
        set(_enc_sha1 "")
        set(_sfo_disc "")
        set(_marker "")
        set(_edition "")
        set(_edition_name "")
        foreach(line IN LISTS _lines)
            if(line MATCHES "^\\[\\[?([a-z_]+)\\]")
                set(_section "${CMAKE_MATCH_1}")
            elseif(line MATCHES "^([a-z0-9_]+) *= *\"?([^\"#]*)\"?")
                set(_key "${CMAKE_MATCH_1}")
                string(STRIP "${CMAKE_MATCH_2}" _value)
                if(_section STREQUAL "")
                    if(_key STREQUAL "disc_id")
                        set(_disc "${_value}")
                    elseif(_key STREQUAL "disc_version")
                        set(_version "${_value}")
                    elseif(_key STREQUAL "market")
                        set(_market "${_value}")
                    elseif(_key STREQUAL "status")
                        set(_status "${_value}")
                    elseif(_key STREQUAL "sfo_disc_id")
                        set(_sfo_disc "${_value}")
                    elseif(_key STREQUAL "marker_file")
                        set(_marker "${_value}")
                    elseif(_key STREQUAL "edition")
                        set(_edition "${_value}")
                    elseif(_key STREQUAL "edition_name")
                        set(_edition_name "${_value}")
                    endif()
                elseif(_section STREQUAL "accepted_dumps")
                    if(_key STREQUAL "size")
                        set(_dump_size "${_value}")
                    elseif(_key STREQUAL "sha1")
                        string(APPEND _dumps "{${_dump_size}ULL, \"${_value}\"}, ")
                    endif()
                elseif(_section STREQUAL "encrypted_executable")
                    if(_key STREQUAL "size")
                        set(_enc_size "${_value}")
                    elseif(_key STREQUAL "sha1")
                        set(_enc_sha1 "${_value}")
                    endif()
                elseif(_section STREQUAL "dev_executable")
                    if(_key STREQUAL "size")
                        set(_exe_size "${_value}")
                    elseif(_key STREQUAL "sha1")
                        set(_exe_sha1 "${_value}")
                    endif()
                endif()
            endif()
        endforeach()
        string(APPEND _catalog_text
            "{\"${game}\", \"${_title}\", \"${_disc}\", \"${_version}\", \"${_market}\", \"${_status}\", {${_dumps}}, ${_exe_size}ULL, \"${_exe_sha1}\", ${_enc_size}ULL, \"${_enc_sha1}\", \"${_sfo_disc}\", \"${_marker}\", \"${_edition}\", \"${_edition_name}\"},\n")
    endforeach()
endforeach()
file(CONFIGURE OUTPUT ${_catalog} CONTENT "${_catalog_text}")

# ------------------------------------------------------------------ executable
add_subdirectory(${CMAKE_SOURCE_DIR}/third_party/ppsspp_prx ${CMAKE_BINARY_DIR}/third_party/ppsspp_prx)

set(_launcher_sources
    native/launcher.cpp native/settings.cpp
    native/json.cpp
    native/hash.cpp
    native/platform.cpp
    native/probe.cpp
    native/updater.cpp
    native/cpu_sensor.cpp
    native/install/data_dir.cpp
    native/install/executable_preparation.cpp
    native/install/installer.cpp
    native/fuc_config.cpp native/fdx_config.cpp
    native/install/prx_decryptor.cpp
)

add_executable(mhf_launcher
    native/main.cpp native/cli.cpp native/service.cpp
    ${_launcher_sources}
    ${_ui_cpp}
    ${_icon_cpp}
)
target_include_directories(mhf_launcher PRIVATE native ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(mhf_launcher PRIVATE mhf_core mhf_psp_tools mhf_webview mhf_prx mhf_texture_pack mhf_launcher_friends)
target_compile_definitions(mhf_launcher PRIVATE MHF_VERSION_STRING="${PROJECT_VERSION}")
set_target_properties(mhf_launcher PROPERTIES OUTPUT_NAME MHForever) # MHForever.exe on Windows
if(WIN32)
    set_target_properties(mhf_launcher PROPERTIES WIN32_EXECUTABLE ON)
    target_sources(mhf_launcher PRIVATE ${MHF_WINDOWS_ICON_RC})
    target_link_libraries(mhf_launcher PRIVATE comdlg32 dwmapi bcrypt shell32 ole32 ws2_32)
    if(MINGW OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_link_options(mhf_launcher PRIVATE -mwindows)
    endif()
endif()
mhf_target_warnings(mhf_launcher)

# The launcher without a window (cli.hpp): `--install`, `--list`, `--set`, `--play`, `--update`. It links no web view and,
# on Linux, no GTK (MHF_NO_GTK), so it starts where WebKitGTK is missing (SteamOS on the Steam Deck). It is built whenever
# the launcher is, into the same folder, because it starts the game programs that sit next to the launcher.
add_executable(mhf_launcher_cli
    native/cli_main.cpp
    native/cli.cpp
    ${_launcher_sources}
)
target_include_directories(mhf_launcher_cli PRIVATE native ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(mhf_launcher_cli PRIVATE mhf_core mhf_psp_tools mhf_prx mhf_texture_pack ${CMAKE_DL_LIBS} mhf_launcher_friends)
target_compile_definitions(mhf_launcher_cli PRIVATE MHF_VERSION_STRING="${PROJECT_VERSION}" MHF_NO_GTK)
set_target_properties(mhf_launcher_cli PROPERTIES OUTPUT_NAME MHForever-cli)
if(WIN32)
    target_link_libraries(mhf_launcher_cli PRIVATE comdlg32 dwmapi bcrypt shell32 ole32 ws2_32)
endif()
mhf_target_warnings(mhf_launcher_cli)
add_dependencies(mhf_launcher mhf_launcher_cli)

# The native launcher being built (docs/superpowers/plans/2026-12-08-native-launcher.md): an SDL window drawn with the
# overlay painter, in place of the web view. MHForever-native until it replaces MHForever.
# The toolkit (drawing, layout, animation, widgets), shared with its tests.
# Friends over Nostr (docs/14-rooms-and-friends.md section 4.3): the port of launcher/ui/src/friendNetwork.ts.
# Uses Json: the executables that link it compile native/json.cpp, as they all do.
add_library(mhf_launcher_friends STATIC native/friends/crypto.cpp native/friends/relay.cpp native/friends/network.cpp native/friends/hub.cpp)
target_include_directories(mhf_launcher_friends PUBLIC native)
target_link_libraries(mhf_launcher_friends PUBLIC mbedtls mbedx509 mbedcrypto secp256k1)
if(WIN32)
    target_link_libraries(mhf_launcher_friends PUBLIC ws2_32 crypt32)
endif()
mhf_target_warnings(mhf_launcher_friends)

add_library(mhf_launcher_ui STATIC native/ui/anim.cpp native/ui/background.cpp native/ui/canvas.cpp native/ui/focus.cpp native/ui/gallery.cpp native/ui/icons.cpp native/ui/layout.cpp native/ui/path.cpp native/ui/rows.cpp native/ui/ui.cpp native/ui/widgets.cpp)
target_include_directories(mhf_launcher_ui PUBLIC native/ui)
target_link_libraries(mhf_launcher_ui PUBLIC mhf_core_host PRIVATE mhf_stb_truetype)
mhf_target_warnings(mhf_launcher_ui)

# The rail's logo, embedded.
set(_logo_cpp ${CMAKE_CURRENT_BINARY_DIR}/launcher_logo.cpp)
add_custom_command(
    OUTPUT ${_logo_cpp}
    COMMAND ${CMAKE_COMMAND} -DINPUT=${PROJECT_SOURCE_DIR}/assets/branding/icon-128.png -DOUTPUT=${_logo_cpp}
            -DSYMBOL=kLauncherLogoPng "-DCOMMENT=assets/branding/icon-128.png" -P ${CMAKE_CURRENT_SOURCE_DIR}/embed.cmake
    DEPENDS ${PROJECT_SOURCE_DIR}/assets/branding/icon-128.png ${CMAKE_CURRENT_SOURCE_DIR}/embed.cmake
    COMMENT "Embedding the launcher's logo"
    VERBATIM)
# The launcher without its window (service.hpp), for the native launcher: no GTK, the dialogs are SDL's.
add_library(mhf_launcher_service STATIC native/service.cpp ${_launcher_sources})
target_include_directories(mhf_launcher_service PUBLIC native ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(mhf_launcher_service PUBLIC mhf_core mhf_psp_tools mhf_prx mhf_texture_pack ${CMAKE_DL_LIBS})
target_compile_definitions(mhf_launcher_service PUBLIC MHF_VERSION_STRING="${PROJECT_VERSION}" MHF_NO_GTK)
if(WIN32)
    target_link_libraries(mhf_launcher_service PUBLIC comdlg32 dwmapi bcrypt shell32 ole32 ws2_32)
endif()
mhf_target_warnings(mhf_launcher_service)
# The launcher's frame and pages, over a Backend (tested with a fake one).
add_library(mhf_launcher_shell STATIC native/ui/shell.cpp native/ui/home.cpp native/ui/library.cpp native/ui/settings_page.cpp native/ui/game_settings.cpp native/ui/controls.cpp native/ui/friends.cpp)
target_link_libraries(mhf_launcher_shell PUBLIC mhf_launcher_ui mhf_launcher_service mhf_launcher_friends)
mhf_target_warnings(mhf_launcher_shell)

add_executable(mhf_launcher_native native/ui/main.cpp native/ui/app.cpp native/ui/access.cpp native/ui/service_backend.cpp
    ${_logo_cpp})
if(TARGET mhf_accesskit)
    target_link_libraries(mhf_launcher_native PRIVATE mhf_accesskit)
    target_compile_definitions(mhf_launcher_native PRIVATE MHF_ACCESSKIT)
endif()
target_include_directories(mhf_launcher_native PRIVATE native ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(mhf_launcher_native PRIVATE mhf_launcher_shell mhf_core_host mhf_overlay mhf_stb_image)
set_target_properties(mhf_launcher_native PROPERTIES OUTPUT_NAME MHForever-native)
if(WIN32)
    set_target_properties(mhf_launcher_native PROPERTIES WIN32_EXECUTABLE ON)
endif()
mhf_target_warnings(mhf_launcher_native)
add_dependencies(mhf_launcher mhf_launcher_native)
# Its fonts, next to it in fonts/ (as the games' are): Sora and Manrope, Liberation Sans and Noto Sans JP after them.
add_custom_command(TARGET mhf_launcher_native POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:mhf_launcher_native>/fonts
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${PROJECT_SOURCE_DIR}/third_party/fonts/sora/Sora-400.ttf ${PROJECT_SOURCE_DIR}/third_party/fonts/sora/Sora-600.ttf
            ${PROJECT_SOURCE_DIR}/third_party/fonts/sora/Sora-700.ttf ${PROJECT_SOURCE_DIR}/third_party/fonts/sora/Sora-800.ttf
            ${PROJECT_SOURCE_DIR}/third_party/fonts/sora/LICENSE-Sora
            ${PROJECT_SOURCE_DIR}/third_party/fonts/manrope/Manrope-400.ttf
            ${PROJECT_SOURCE_DIR}/third_party/fonts/manrope/Manrope-500.ttf
            ${PROJECT_SOURCE_DIR}/third_party/fonts/manrope/Manrope-600.ttf
            ${PROJECT_SOURCE_DIR}/third_party/fonts/manrope/Manrope-700.ttf
            ${PROJECT_SOURCE_DIR}/third_party/fonts/manrope/Manrope-800.ttf
            ${PROJECT_SOURCE_DIR}/third_party/fonts/manrope/LICENSE-Manrope
            ${PROJECT_SOURCE_DIR}/third_party/fonts/liberation-sans/LiberationSans-Regular.ttf
            $<TARGET_FILE_DIR:mhf_launcher_native>/fonts/
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${MHF_NOTO_SANS_JP}
            $<TARGET_FILE_DIR:mhf_launcher_native>/fonts/NotoSansJP-Regular.otf
    VERBATIM)

# Windows: the sensor service (sensors/mhf_sensors.cpp, perf/cpu_sensor.hpp), the CPU temperature through PawnIO. The
# launcher runs it elevated to install it when the player turns the kernel driver metrics on.
if(WIN32)
    add_executable(mhf_sensors sensors/mhf_sensors.cpp)
    target_include_directories(mhf_sensors PRIVATE ${PROJECT_SOURCE_DIR}/core)
    target_link_libraries(mhf_sensors PRIVATE advapi32 bcrypt shell32 ole32)
    set_target_properties(mhf_sensors PROPERTIES OUTPUT_NAME mhf-sensors)
    mhf_target_warnings(mhf_sensors)
    add_dependencies(mhf_launcher mhf_sensors)
endif()

# The launcher starts each game's program from its own folder, so building the launcher also builds every game program
# that exists (a game target exists only when its generated code is configured) and places it (with its fonts) next to the launcher.
# The copying is a target of its own that runs on every build of the launcher: a change to the game alone does not relink
# the launcher, and the folder would keep the previous game.
foreach(game IN LISTS MHF_GAMES)
    if(TARGET ${game})
        set(_place_commands
            COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:${game}> $<TARGET_FILE_DIR:mhf_launcher>
            COMMAND ${CMAKE_COMMAND} -E copy_directory $<TARGET_FILE_DIR:${game}>/fonts $<TARGET_FILE_DIR:mhf_launcher>/fonts)
        if(WIN32 AND MHF_FFMPEG_WINDOWS_DLL_FILES) # the game loads FFmpeg from its own folder, which is this one now
            list(APPEND _place_commands
                COMMAND ${CMAKE_COMMAND} -E copy_if_different ${MHF_FFMPEG_WINDOWS_DLL_FILES} $<TARGET_FILE_DIR:mhf_launcher>)
        endif()
        add_custom_target(mhf_place_${game} ${_place_commands}
            DEPENDS ${game}
            COMMENT "Placing ${game}, its fonts and its DLLs next to the launcher"
            VERBATIM)
        add_dependencies(mhf_launcher mhf_place_${game})
    endif()
endforeach()

# ------------------------------------------------------------------ install (Linux)
# `cmake --install build/linux-clang --prefix ~/.local` puts the launcher, the game (when it was built), the fonts,
# the desktop entry and the icon where the desktop finds them.
if(UNIX AND NOT APPLE)
    install(TARGETS mhf_launcher mhf_launcher_cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    foreach(game IN LISTS MHF_GAMES)
        if(TARGET ${game})
            install(TARGETS ${game} RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
            set(_installs_games ON)
        endif()
    endforeach()
    if(_installs_games)
        install(DIRECTORY ${PROJECT_SOURCE_DIR}/third_party/fonts/liberation-sans/
                DESTINATION ${CMAKE_INSTALL_BINDIR}/fonts
                FILES_MATCHING PATTERN "*.ttf" PATTERN "LICENSE")
        install(DIRECTORY ${PROJECT_SOURCE_DIR}/third_party/fonts/selawik/
                DESTINATION ${CMAKE_INSTALL_BINDIR}/fonts
                FILES_MATCHING PATTERN "*.ttf" PATTERN "LICENSE-Selawik")
        install(FILES ${MHF_NOTO_SANS_JP} DESTINATION ${CMAKE_INSTALL_BINDIR}/fonts RENAME NotoSansJP-Regular.otf)
        install(FILES ${PROJECT_SOURCE_DIR}/third_party/fonts/noto-sans-jp/LICENSE
                DESTINATION ${CMAKE_INSTALL_BINDIR}/fonts RENAME LICENSE-NotoSansJP)
        install(DIRECTORY ${PROJECT_SOURCE_DIR}/assets/hd-text/ DESTINATION ${CMAKE_INSTALL_BINDIR}/fonts/hd-text)
    endif()
    install(FILES ${PROJECT_SOURCE_DIR}/packaging/linux/MHForever.desktop
            DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    foreach(size 16 32 64 128 256 512)
        install(FILES ${PROJECT_SOURCE_DIR}/assets/branding/icon-${size}.png
                DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/${size}x${size}/apps RENAME mhforever.png)
    endforeach()
    install(FILES ${PROJECT_SOURCE_DIR}/LICENSE ${PROJECT_SOURCE_DIR}/THIRD_PARTY.md
            DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/MHForever)
endif()

# ------------------------------------------------------------------ tests
if(MHF_BUILD_TESTS)
    add_executable(test_launcher tests/test_launcher.cpp native/launcher.cpp native/settings.cpp native/json.cpp native/hash.cpp
                                 native/platform.cpp native/updater.cpp native/cpu_sensor.cpp native/install/data_dir.cpp
                                 native/install/executable_preparation.cpp native/install/installer.cpp
                                 native/install/prx_decryptor.cpp native/fuc_config.cpp native/fdx_config.cpp
                                 native/probe.cpp native/service.cpp ${_icon_cpp})
    target_include_directories(test_launcher PRIVATE native ${CMAKE_CURRENT_BINARY_DIR})
    target_link_libraries(test_launcher PRIVATE mhf_core mhf_psp_tools mhf_webview mhf_prx mhf_texture_pack)
    if(WIN32)
        target_link_libraries(test_launcher PRIVATE comdlg32 dwmapi bcrypt shell32 ole32 ws2_32) # platform.cpp, data_dir.cpp, probe.cpp
    endif()
    target_compile_definitions(test_launcher PRIVATE MHF_VERSION_STRING="${PROJECT_VERSION}")
    add_test(NAME launcher_core COMMAND test_launcher)

    # The program without a window, on an empty data folder of its own (never the player's): it reports its version, lists
    # no copies, and keeps a setting within what the game accepts.
    add_test(NAME launcher_cli_version COMMAND mhf_launcher_cli --version)
    set_tests_properties(launcher_cli_version PROPERTIES PASS_REGULAR_EXPRESSION "^MHForever ${PROJECT_VERSION}")
    add_test(NAME launcher_cli_list COMMAND mhf_launcher_cli --list)
    set_tests_properties(launcher_cli_list PROPERTIES PASS_REGULAR_EXPRESSION "No copy of the game yet"
                         ENVIRONMENT "MHF_DATA_DIR=${CMAKE_CURRENT_BINARY_DIR}/cli_test_data")

    # The installer on a synthetic disc image and a fake decryptor: no game data.
    add_executable(test_install tests/test_install.cpp native/install/data_dir.cpp native/install/executable_preparation.cpp
                                native/install/installer.cpp native/install/prx_decryptor.cpp native/hash.cpp native/json.cpp)
    target_include_directories(test_install PRIVATE native)
    target_link_libraries(test_install PRIVATE mhf_psp_tools mhf_prx)
    if(WIN32)
        target_link_libraries(test_install PRIVATE shell32 ole32) # data_dir.cpp
    endif()
    mhf_target_warnings(test_install)
    add_test(NAME launcher_install COMMAND test_install)

    # The native launcher's drawing, without a window.
    add_executable(test_launcher_ui tests/test_launcher_ui.cpp)
    target_include_directories(test_launcher_ui PRIVATE ${PROJECT_SOURCE_DIR}/tests/support)
    target_link_libraries(test_launcher_ui PRIVATE mhf_launcher_ui)
    target_compile_definitions(test_launcher_ui PRIVATE MHF_FONTS_DIR="${PROJECT_SOURCE_DIR}/third_party/fonts")
    mhf_target_warnings(test_launcher_ui)
    add_test(NAME launcher_ui COMMAND test_launcher_ui)
    # The frame and Home over a fake launcher.
    add_executable(test_launcher_shell tests/test_launcher_shell.cpp)
    target_include_directories(test_launcher_shell PRIVATE ${PROJECT_SOURCE_DIR}/tests/support)
    target_link_libraries(test_launcher_shell PRIVATE mhf_launcher_shell)
    target_compile_definitions(test_launcher_shell PRIVATE MHF_FONTS_DIR="${PROJECT_SOURCE_DIR}/third_party/fonts")
    mhf_target_warnings(test_launcher_shell)
    add_test(NAME launcher_shell COMMAND test_launcher_shell)
    # Friends' cryptography against the BIP-340 and NIP-44 vectors and the web launcher's values.
    add_executable(test_friends_crypto tests/test_friends_crypto.cpp native/json.cpp)
    target_include_directories(test_friends_crypto PRIVATE native ${PROJECT_SOURCE_DIR}/tests/support)
    target_link_libraries(test_friends_crypto PRIVATE mhf_launcher_friends)
    target_compile_definitions(test_friends_crypto PRIVATE MHF_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
    mhf_target_warnings(test_friends_crypto)
    add_test(NAME launcher_friends_crypto COMMAND test_friends_crypto)
    # The relay pool against a local relay (tests/relay_server.hpp).
    add_executable(test_friends_relay tests/test_friends_relay.cpp native/json.cpp)
    target_include_directories(test_friends_relay PRIVATE native ${PROJECT_SOURCE_DIR}/tests/support)
    target_link_libraries(test_friends_relay PRIVATE mhf_launcher_friends)
    mhf_target_warnings(test_friends_relay)
    add_test(NAME launcher_friends_relay COMMAND test_friends_relay)
    # Friends end to end over the local relay.
    add_executable(test_friends_network tests/test_friends_network.cpp native/json.cpp)
    target_include_directories(test_friends_network PRIVATE native ${PROJECT_SOURCE_DIR}/tests/support)
    target_link_libraries(test_friends_network PRIVATE mhf_launcher_friends)
    mhf_target_warnings(test_friends_network)
    add_test(NAME launcher_friends_network COMMAND test_friends_network)
    # Not a test: a second player on the public relays, for trying Friends by hand.
    add_executable(friends_peer tests/friends_peer.cpp native/json.cpp)
    target_include_directories(friends_peer PRIVATE native)
    target_link_libraries(friends_peer PRIVATE mhf_launcher_friends)
    mhf_target_warnings(friends_peer)
    # Not a test: draws the controls to a PNG to compare with the web launcher by eye.
    add_executable(launcher_ui_gallery tests/ui_gallery.cpp)
    target_link_libraries(launcher_ui_gallery PRIVATE mhf_launcher_ui mhf_stb_image)
    target_compile_definitions(launcher_ui_gallery PRIVATE MHF_FONTS_DIR="${PROJECT_SOURCE_DIR}/third_party/fonts")
    mhf_target_warnings(launcher_ui_gallery)
endif()
