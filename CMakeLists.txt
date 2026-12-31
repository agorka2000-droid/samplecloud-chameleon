# SampleCloud Chameleon: a plugin that hosts the synth a sample.cloud preset is for, loads it and
# applies the preset. Native CLAP; VST3 through clap-wrapper.
#
# Targets:
#   scc_host                 hosting CLAP and VST3 plugins (static)
#   scc-scan                 lists the plugins of one module; Chameleon runs it out of process
#   scc-render               hosts one plugin, applies a preset, renders a WAV (tests)
#   SampleCloudChameleon_clap / _vst3 / _auv2 (macOS) / _standalone   the plugin and the app
#
# Windows and macOS. On macOS build a universal binary with -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64".

cmake_minimum_required(VERSION 3.21)
set(CMAKE_OSX_DEPLOYMENT_TARGET "10.15" CACHE STRING "Minimum macOS version")
project(SampleCloudChameleon VERSION 0.1.30 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set_property(GLOBAL PROPERTY USE_FOLDERS ON)
# Static MSVC runtime: the plugin needs no VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
if(MSVC)
    # Release builds keep their symbols, a .pdb beside each binary (the installer leaves them out):
    # crash dumps of a release build can be read with them. /OPT keeps the binaries as they were.
    add_compile_options($<$<CONFIG:Release>:/Zi>)
    add_link_options($<$<CONFIG:Release>:/DEBUG> $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
endif()
if(APPLE)
    enable_language(OBJC OBJCXX)
    set(CMAKE_OBJCXX_STANDARD 17)
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
elseif(NOT WIN32)
    message(FATAL_ERROR "SampleCloud Chameleon builds on Windows and macOS only for now")
endif()

include(cmake/Dependencies.cmake)

function(scc_set_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /wd4100)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wno-unused-parameter)
    endif()
endfunction()

# --- hosting ---
add_library(scc_host STATIC
    src/host/clap_hosted.cpp
    src/host/format.cpp
    src/host/fxp.cpp
    src/host/fxp.h
    src/host/guarded_plugin.cpp
    src/host/dialog_label.cpp
    src/host/dialog_label.h
    src/host/hosted_plugin.cpp
    src/host/hosted_plugin.h
    src/host/juce_state.cpp
    src/host/juce_state.h
    src/host/module_loader.cpp
    src/host/module_loader.h
    src/host/preset_files.cpp
    src/host/preset_files.h
    src/host/state_layers.cpp
    src/host/state_layers.h
    src/host/preview_render.cpp
    src/host/preview_render.h
    src/host/sound_analysis.cpp
    src/host/sound_analysis.h
    src/host/vst3_hosted.cpp)
target_include_directories(scc_host PUBLIC src)
target_link_libraries(scc_host PUBLIC clap nlohmann_json::nlohmann_json PRIVATE scc_vst3_hosting scc_miniz)
if(WIN32)
    target_compile_definitions(scc_host PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
else()
    target_link_libraries(scc_host PRIVATE ${CMAKE_DL_LIBS})
endif()
if(APPLE)
    target_link_libraries(scc_host PRIVATE "-framework CoreFoundation") # module_loader.cpp: CLAP bundles
endif()
scc_set_warnings(scc_host)
set_target_properties(scc_host PROPERTIES FOLDER plugin)

# --- tools ---
add_executable(scc-scan tools/scc_scan.cpp)
target_link_libraries(scc-scan PRIVATE scc_host scc_vst3_hosting scc_vst3_base nlohmann_json::nlohmann_json)
add_executable(scc-render tools/scc_render.cpp)
target_link_libraries(scc-render PRIVATE scc_host scc_vst3_hosting scc_vst3_base)
foreach(t scc-scan scc-render)
    if(WIN32)
        target_link_libraries(${t} PRIVATE shell32 ole32)
        target_compile_definitions(${t} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    endif()
    scc_set_warnings(${t})
    set_target_properties(${t} PROPERTIES FOLDER tools)
endforeach()

# --- the plugin ---
set(SCC_VERSION ${PROJECT_VERSION})
set(SCC_NAME "SampleCloud Chameleon")
set(SCC_ID "cloud.sample.chameleon")
set(SCC_VENDOR "sample.cloud")
set(SCC_URL "https://sample.cloud")
set(SCC_DEFAULT_SIZE "940x600") # the editor's Browse view (EditorWindow::kDefaultWidth / kDefaultHeight)
# Chameleon signs in with the public OAuth client of SampleCloud Player and shares its credential
# store, so one sign-in covers both plugins. Modified builds should ask for a client id of their own.
set(SCC_OAUTH_CLIENT_ID "app_01M936G6Y5F4ZV20508K5Y4NCC" CACHE STRING "sample.cloud OAuth client id")
set(SCC_TOKEN_STORE_NAME "SampleCloud Player" CACHE STRING "credential store shared with SampleCloud Player")
string(TIMESTAMP SCC_YEAR "%Y")
configure_file(src/plugin_info.h.in ${CMAKE_CURRENT_BINARY_DIR}/generated/plugin_info.h @ONLY)
# The build date shown next to the version: refreshed on each build, rewritten only when the day changes.
set(SCC_BUILD_DATE_CPP ${CMAKE_CURRENT_BINARY_DIR}/generated/build_date.cpp)
add_custom_target(scc_build_date
    COMMAND ${CMAKE_COMMAND} -DOUT=${SCC_BUILD_DATE_CPP} -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/WriteBuildDate.cmake
    BYPRODUCTS ${SCC_BUILD_DATE_CPP}
    COMMENT "Build date"
    VERBATIM)
set_target_properties(scc_build_date PROPERTIES FOLDER tools)
include(cmake/EmbedFiles.cmake)
set(SCC_FONT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/resources/fonts)
scc_embed_files(${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_files.cpp
    FontRegular ${SCC_FONT_DIR}/IBMPlexSansCondensed-Regular.ttf
    FontMedium ${SCC_FONT_DIR}/IBMPlexSansCondensed-Medium.ttf
    FontSemiBold ${SCC_FONT_DIR}/IBMPlexSansCondensed-SemiBold.ttf
    ProfileVital ${CMAKE_CURRENT_SOURCE_DIR}/profiles/vital.json
    ProfileOdin2 ${CMAKE_CURRENT_SOURCE_DIR}/profiles/odin2.json
    ProfileSurgeXt ${CMAKE_CURRENT_SOURCE_DIR}/profiles/surge-xt.json
    ProfileVaporizer2 ${CMAKE_CURRENT_SOURCE_DIR}/profiles/vaporizer2.json
    ProfilePodolski ${CMAKE_CURRENT_SOURCE_DIR}/profiles/podolski.json
    ProfileTyrellN6 ${CMAKE_CURRENT_SOURCE_DIR}/profiles/tyrelln6.json
    ProfileZebralette3 ${CMAKE_CURRENT_SOURCE_DIR}/profiles/zebralette3.json
    ProfileBazilleCM ${CMAKE_CURRENT_SOURCE_DIR}/profiles/bazillecm.json)

set(SCC_SOURCES
    src/build_date.h
    ${SCC_BUILD_DATE_CPP}
    src/chameleon_plugin.cpp
    src/chameleon_plugin.h
    src/clap_host_requests.h
    src/chameleon_state.cpp
    src/chameleon_state.h
    src/cloud_session.cpp
    src/upload_plan.cpp
    src/preset_sort.cpp src/own_tags.cpp
    src/synth_build.cpp src/synth_build.h src/synth_installer.cpp src/synth_installer.h
    src/wrapped_text.cpp
    src/wrapped_text.h
    src/phrase_book.cpp
    src/phrase_book.h
    src/cloud_session.h
    src/editor_platform.h
    src/editor_ui.cpp
    src/editor_ui.h
    src/editor_window.h
    src/embedded_files.h
    ${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_files.cpp
    src/mcp/mcp_hub.cpp
    src/mcp/mcp_hub.h
    src/mcp/listen.cpp
    src/mcp/listen.h
    src/mcp/mcp_server.cpp
    src/mcp/mcp_server.h
    src/patch_info.cpp
    src/patch_info.h
    src/plugin_entry.cpp
    src/plugin_entry.h
    src/plugin_info.h.in
    src/plugin_registry.cpp
    src/plugin_registry.h
    src/preview_job.cpp
    src/audition.cpp
    src/pattern.cpp
    src/pattern.h
    src/pattern_player.cpp
    src/pattern_player.h
    src/preview_job.h
    src/product_match.cpp
    src/product_match.h
    src/scan_process.cpp
    src/scan_process.h
    src/settings.cpp
    src/settings.h
    src/synth_profile.cpp
    src/synth_profile.h
    src/theme.cpp
    src/theme.h)
if(WIN32)
    list(APPEND SCC_SOURCES src/win32/editor_platform_win32.cpp src/win32/editor_window_win32.cpp src/win32/crash_dumps_win32.cpp)
else()
    list(APPEND SCC_SOURCES src/mac/editor_platform_mac.mm src/mac/editor_window_mac.mm)
endif()

add_library(SampleCloudChameleon-impl STATIC ${SCC_SOURCES})
add_dependencies(SampleCloudChameleon-impl scc_build_date)
target_include_directories(SampleCloudChameleon-impl PRIVATE src ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_link_libraries(SampleCloudChameleon-impl
    PUBLIC clap clap-wrapper-extensions scc_host
    PRIVATE samplecloud::samplecloud nlohmann_json::nlohmann_json scc_imgui scc_httplib)
if(WIN32)
    target_link_libraries(SampleCloudChameleon-impl PRIVATE ole32 shell32 uuid windowscodecs bcrypt)
    target_compile_definitions(SampleCloudChameleon-impl PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
else()
    target_link_libraries(SampleCloudChameleon-impl PRIVATE "-framework Cocoa" "-framework Metal" "-framework QuartzCore" "-framework ImageIO")
    target_compile_options(SampleCloudChameleon-impl PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
    # Objective-C class names are process-wide: suffix them with the version (editor_window_mac.mm).
    target_compile_definitions(SampleCloudChameleon-impl PRIVATE SCC_OBJC_SUFFIX=_${SCC_OBJC_SUFFIX})
endif()
scc_set_warnings(SampleCloudChameleon-impl)
set_target_properties(SampleCloudChameleon-impl PROPERTIES FOLDER plugin)

set(SCC_FORMATS CLAP VST3)
if(APPLE)
    list(APPEND SCC_FORMATS AUV2)
endif()

make_clapfirst_plugins(
    TARGET_NAME SampleCloudChameleon
    IMPL_TARGET SampleCloudChameleon-impl
    OUTPUT_NAME "${SCC_NAME}"
    ENTRY_SOURCE src/clap_entry.cpp
    BUNDLE_IDENTIFIER "${SCC_ID}"
    BUNDLE_VERSION "${SCC_VERSION}"
    COPY_AFTER_BUILD FALSE
    WINDOWS_FOLDER_VST3 TRUE
    PLUGIN_FORMATS ${SCC_FORMATS}
    ASSET_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins"
    AUV2_MANUFACTURER_NAME "${SCC_VENDOR}"
    AUV2_MANUFACTURER_CODE "SmCl"
    AUV2_SUBTYPE_CODE "ScCh"
    AUV2_INSTRUMENT_TYPE "aumu"
    # the app: clap-wrapper's standalone host (audio and MIDI settings) around the plugin
    STANDALONE_CONFIGURATIONS standalone "${SCC_NAME}" "${SCC_ID}"
    STANDALONE_WINDOW_SIZE "${SCC_DEFAULT_SIZE}"
    STANDALONE_BACKGROUND_COLOR "#0D1015")
# The .vst3 gets the VST3 SDK's base library from clap-wrapper; the other formats need it for hosting VST3.
foreach(t SampleCloudChameleon_clap SampleCloudChameleon_auv2 SampleCloudChameleon_standalone)
    if(TARGET ${t})
        target_link_libraries(${t} PRIVATE scc_vst3_hosting scc_vst3_base)
    endif()
endforeach()
if(APPLE)
    target_link_libraries(SampleCloudChameleon_vst3 PRIVATE scc_vst3_threadchecker)
endif()
foreach(t SampleCloudChameleon_clap SampleCloudChameleon_vst3 SampleCloudChameleon_auv2 SampleCloudChameleon_standalone SampleCloudChameleon_all)
    if(TARGET ${t})
        set_target_properties(${t} PROPERTIES FOLDER plugin)
    endif()
endforeach()

# The plugin scanner that ships with each build (scan_process.cpp): next to the Windows app, and in
# Contents/Helpers of every macOS bundle. The Windows plugins scan with rundll32 and need none.
if(WIN32)
    add_dependencies(SampleCloudChameleon_standalone scc-scan)
    add_custom_command(TARGET SampleCloudChameleon_standalone POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:scc-scan>" "$<TARGET_FILE_DIR:SampleCloudChameleon_standalone>/scc-scan.exe")
else()
    foreach(t SampleCloudChameleon_clap SampleCloudChameleon_vst3 SampleCloudChameleon_auv2 SampleCloudChameleon_standalone)
        add_dependencies(${t} scc-scan)
        add_custom_command(TARGET ${t} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_BUNDLE_CONTENT_DIR:${t}>/Helpers"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:scc-scan>" "$<TARGET_BUNDLE_CONTENT_DIR:${t}>/Helpers/scc-scan")
    endforeach()
endif()

# A local Windows build replaces the installed plugins and app, so hosts load what was just built.
# CI sets CI and builds without it.
if(WIN32 AND NOT DEFINED ENV{CI})
    set(scc_install_default ON)
else()
    set(scc_install_default OFF)
endif()
option(SCC_INSTALL_AFTER_BUILD "After each Release build, copy the plugins to Common Files and the app over its installed copy" ${scc_install_default})
if(SCC_INSTALL_AFTER_BUILD AND WIN32)
    set(scc_common "$ENV{CommonProgramW6432}")
    if(NOT scc_common)
        set(scc_common "C:/Program Files/Common Files")
    endif()
    file(TO_CMAKE_PATH "${scc_common}" scc_common)
    set(scc_programs "$ENV{ProgramW6432}")
    if(NOT scc_programs)
        set(scc_programs "C:/Program Files")
    endif()
    file(TO_CMAKE_PATH "${scc_programs}" scc_programs)
    set(scc_install_script ${CMAKE_CURRENT_SOURCE_DIR}/cmake/InstallLocal.cmake)
    add_custom_command(TARGET SampleCloudChameleon_clap POST_BUILD
        COMMAND ${CMAKE_COMMAND} -DCONFIG=$<CONFIG> "-DDEST=${scc_common}/CLAP"
            "-DFILES=$<TARGET_FILE:SampleCloudChameleon_clap>" -P ${scc_install_script}
        VERBATIM)
    add_custom_command(TARGET SampleCloudChameleon_vst3 POST_BUILD
        COMMAND ${CMAKE_COMMAND} -DCONFIG=$<CONFIG> "-DDEST=${scc_common}/VST3/${SCC_NAME}.vst3/Contents/x86_64-win"
            "-DFILES=$<TARGET_FILE:SampleCloudChameleon_vst3>;$<TARGET_PDB_FILE:SampleCloudChameleon_vst3>" -P ${scc_install_script}
        VERBATIM)
    # The app only where the installer put it: a build does not install the app on a machine without it.
    if(EXISTS "${scc_programs}/${SCC_NAME}/${SCC_NAME}.exe")
        add_custom_command(TARGET SampleCloudChameleon_standalone POST_BUILD
            COMMAND ${CMAKE_COMMAND} -DCONFIG=$<CONFIG> "-DDEST=${scc_programs}/${SCC_NAME}"
                "-DFILES=$<TARGET_FILE:SampleCloudChameleon_standalone>;$<TARGET_FILE_DIR:SampleCloudChameleon_standalone>/scc-scan.exe" -P ${scc_install_script}
            VERBATIM)
    endif()
endif()

# --- test host ---
option(SCC_BUILD_TESTS "Build scc-test-host and register the ctests" ON)
if(SCC_BUILD_TESTS)
    enable_testing()
    add_executable(scc-test-host tools/scc_test_host.cpp src/chameleon_state.cpp src/pattern.cpp src/host/format.cpp)
    target_include_directories(scc-test-host PRIVATE src)
    target_link_libraries(scc-test-host PRIVATE clap nlohmann_json::nlohmann_json)
    if(WIN32)
        target_link_libraries(scc-test-host PRIVATE shell32 ole32 user32 gdi32)
        target_compile_definitions(scc-test-host PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    endif()
    scc_set_warnings(scc-test-host)
    set_target_properties(scc-test-host PROPERTIES FOLDER tools)
    add_dependencies(scc-test-host SampleCloudChameleon_clap)

    add_executable(patch-info-test tools/patch_info_test.cpp src/patch_info.cpp)
    target_include_directories(patch-info-test PRIVATE src)
    scc_set_warnings(patch-info-test)
    set_target_properties(patch-info-test PROPERTIES FOLDER tools)
    add_test(NAME patch_info COMMAND patch-info-test)

    add_executable(state-layers-test tools/state_layers_test.cpp src/host/state_layers.cpp)
    target_include_directories(state-layers-test PRIVATE src)
    scc_set_warnings(state-layers-test)
    set_target_properties(state-layers-test PROPERTIES FOLDER tools)
    add_test(NAME state_layers COMMAND state-layers-test)

    add_executable(synth-profile-test tools/synth_profile_test.cpp src/synth_profile.cpp ${CMAKE_CURRENT_BINARY_DIR}/generated/embedded_files.cpp)
    target_include_directories(synth-profile-test PRIVATE src)
    target_link_libraries(synth-profile-test PRIVATE scc_host)
    scc_set_warnings(synth-profile-test)
    set_target_properties(synth-profile-test PROPERTIES FOLDER tools)
    add_test(NAME synth_profile COMMAND synth-profile-test)

    add_executable(listen-test tools/listen_test.cpp src/mcp/listen.cpp)
    target_include_directories(listen-test PRIVATE src)
    target_link_libraries(listen-test PRIVATE samplecloud::samplecloud nlohmann_json::nlohmann_json)
    scc_set_warnings(listen-test)
    set_target_properties(listen-test PROPERTIES FOLDER tools)
    add_test(NAME listen COMMAND listen-test)

    add_executable(upload-test tools/upload_test.cpp src/upload_plan.cpp src/preset_sort.cpp src/own_tags.cpp src/phrase_book.cpp src/host/preview_render.cpp src/chameleon_state.cpp src/pattern.cpp src/host/format.cpp)
    target_include_directories(upload-test PRIVATE src)
    # sample.cloud's phrases as GET /v1/phrases sends them (SampleCloud packages/core/src/phrases.ts)
    target_compile_definitions(upload-test PRIVATE SCC_PHRASES_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tools/phrases_fixture.json")
    target_link_libraries(upload-test PRIVATE samplecloud::samplecloud nlohmann_json::nlohmann_json)
    scc_set_warnings(upload-test)
    set_target_properties(upload-test PROPERTIES FOLDER tools)
    add_test(NAME upload COMMAND upload-test)

    add_executable(synth-build-test tools/synth_build_test.cpp src/synth_build.cpp)
    target_include_directories(synth-build-test PRIVATE src)
    target_link_libraries(synth-build-test PRIVATE nlohmann_json::nlohmann_json)
    scc_set_warnings(synth-build-test)
    set_target_properties(synth-build-test PROPERTIES FOLDER tools)
    add_test(NAME synth_build COMMAND synth-build-test)

    add_executable(audition-test tools/audition_test.cpp src/audition.cpp src/host/preview_render.cpp)
    target_include_directories(audition-test PRIVATE src)
    scc_set_warnings(audition-test)
    set_target_properties(audition-test PROPERTIES FOLDER tools)
    add_test(NAME audition COMMAND audition-test)

    add_executable(pattern-test tools/pattern_test.cpp src/pattern.cpp src/pattern_player.cpp src/chameleon_state.cpp src/host/format.cpp)
    target_include_directories(pattern-test PRIVATE src)
    target_link_libraries(pattern-test PRIVATE nlohmann_json::nlohmann_json)
    scc_set_warnings(pattern-test)
    set_target_properties(pattern-test PROPERTIES FOLDER tools)
    add_test(NAME pattern COMMAND pattern-test)

    add_executable(wrapped-text-test tools/wrapped_text_test.cpp src/wrapped_text.cpp)
    target_include_directories(wrapped-text-test PRIVATE src)
    target_link_libraries(wrapped-text-test PRIVATE scc_imgui)
    scc_set_warnings(wrapped-text-test)
    set_target_properties(wrapped-text-test PROPERTIES FOLDER tools)
    add_test(NAME wrapped-text COMMAND wrapped-text-test)
endif()

# ctests with the synths Chameleon was tried with, when they are installed (per user or system wide)
if(SCC_BUILD_TESTS AND WIN32)
    file(TO_CMAKE_PATH "$ENV{LOCALAPPDATA}/Programs/Common" SCC_USER_COMMON)
    file(TO_CMAKE_PATH "$ENV{CommonProgramFiles}" SCC_SYSTEM_COMMON)
    find_file(SCC_SURGE_CLAP "Surge XT.clap" PATHS "${SCC_USER_COMMON}/CLAP" "${SCC_SYSTEM_COMMON}/CLAP" NO_DEFAULT_PATH)
    find_path(SCC_SURGE_DATA "patches_factory" PATHS "${SCC_USER_COMMON}/SurgeXTData" "$ENV{ProgramData}/Surge XT" NO_DEFAULT_PATH)
    find_file(SCC_ODIN_VST3 "Odin2.vst3" PATHS "${SCC_USER_COMMON}/VST3" "${SCC_SYSTEM_COMMON}/VST3" NO_DEFAULT_PATH)
    set(SCC_CLAP "$<TARGET_FILE:SampleCloudChameleon_clap>")
    set(SCC_OUT "${CMAKE_BINARY_DIR}/test-out")
    file(MAKE_DIRECTORY "${SCC_OUT}")

    # the crash guard: a plugin that crashes or throws where SCC_CRASHY says is stopped, the host lives on
    add_library(scc-crashy MODULE tools/test_plugins/crashy_clap.cpp)
    target_link_libraries(scc-crashy PRIVATE clap)
    set_target_properties(scc-crashy PROPERTIES PREFIX "" SUFFIX ".clap" FOLDER tools)
    set(SCC_CRASHY "$<TARGET_FILE:scc-crashy>")
    add_test(NAME crash_guard_none COMMAND scc-render clap ${SCC_CRASHY} --out "${SCC_OUT}/crashy_none.wav")
    set(SCC_CRASH_CASES
        "create|load failed: Crashy \\(test\\) crashed while loading \\(a crash, 0xC0000005\\)"
        "init|crashed while loading \\(a crash"
        "activate|caught: Crashy \\(test\\) crashed while activating \\(a crash, 0xC0000005\\)"
        "process|caught: Crashy \\(test\\) crashed while processing audio \\(a crash, 0xC0000005\\)"
        "throw-process|crashed while processing audio \\(an exception\\)"
        "state|crashed while loading a state \\(a crash")
    foreach(case IN LISTS SCC_CRASH_CASES)
        string(REPLACE "|" ";" parts "${case}")
        list(GET parts 0 where)
        list(GET parts 1 expect)
        set(extra)
        if(where STREQUAL "state")
            set(extra --load-state ${SCC_CRASHY}) # any bytes: it crashes on reading them
        endif()
        add_test(NAME crash_guard_${where} COMMAND scc-render clap ${SCC_CRASHY} ${extra} --out "${SCC_OUT}/crashy_${where}.wav")
        set_tests_properties(crash_guard_${where} PROPERTIES ENVIRONMENT "SCC_CRASHY=${where}" PASS_REGULAR_EXPRESSION "${expect}")
    endforeach()
    # Chameleon with the crashing synth in it: the DAW (here scc-test-host) renders to the end, in
    # silence (the synth crashed while the host warmed up)
    foreach(where process throw-process)
        add_test(NAME chameleon_survives_${where} COMMAND scc-test-host ${SCC_CLAP}
            --plugin clap cloud.sample.test.crashy ${SCC_CRASHY} --out "${SCC_OUT}/chameleon_crashy_${where}.wav")
        set_tests_properties(chameleon_survives_${where} PROPERTIES ENVIRONMENT "SCC_CRASHY=${where};SCC_NO_CRASH_DUMPS=1"
            PASS_REGULAR_EXPRESSION "rendered 3.0 s: peak -200.0 dBFS")
    endforeach()
    # a synth that plays only with a whole transport: in Chameleon under a DAW that gives all of it,
    # or no seconds, or no beats; and in the offline renders (previews, MCP)
    foreach(gives tbsmp tbmp tsmp)
        add_test(NAME transport_${gives} COMMAND scc-test-host ${SCC_CLAP} --plugin clap cloud.sample.test.crashy ${SCC_CRASHY}
            --transport ${gives} --seconds 1 --out "${SCC_OUT}/chameleon_transport_${gives}.wav")
        set_tests_properties(transport_${gives} PROPERTIES ENVIRONMENT "SCC_CRASHY=needs-transport")
    endforeach()
    add_test(NAME transport_render COMMAND scc-render clap ${SCC_CRASHY} --phrase arp-chord --out "${SCC_OUT}/crashy_transport.wav")
    set_tests_properties(transport_render PROPERTIES ENVIRONMENT "SCC_CRASHY=needs-transport" PASS_REGULAR_EXPRESSION "\"silent\": ?false")
    # a synth loaded for a preset stays silent until the preset is in it: its loud start sound is not heard
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/crashy.clap-preset" "crashy")
    add_test(NAME quiet_until_the_preset COMMAND scc-test-host ${SCC_CLAP} --serve 3 --audio-thread)
    set_tests_properties(quiet_until_the_preset PROPERTIES
        ENVIRONMENT "SCC_CRASHY=slow-preset;SCC_SWITCH_SYNTH=cloud.sample.test.crashy|${SCC_CRASHY}|${CMAKE_CURRENT_BINARY_DIR}/crashy.clap-preset"
        PASS_REGULAR_EXPRESSION "served: peak 0.25, at the end 0.25")
    # a synth that sends a gesture for every parameter by itself: no slots for them beyond the first 128
    add_test(NAME slots_only_for_touches COMMAND scc-test-host ${SCC_CLAP} --plugin clap cloud.sample.test.crashy ${SCC_CRASHY}
        --serve 4 --save "${SCC_OUT}/chameleon_touch.state")
    set_tests_properties(slots_only_for_touches PROPERTIES ENVIRONMENT "SCC_CRASHY=touch-all" PASS_REGULAR_EXPRESSION " 128 slots mapped")
    if(SCC_SURGE_CLAP AND SCC_SURGE_DATA)
        # an upload's renders (preview, then a long note), each from a fresh instance
        add_executable(preview-job-test tools/preview_job_test.cpp src/preview_job.cpp)
        target_link_libraries(preview-job-test PRIVATE scc_host scc_vst3_hosting scc_vst3_base)
        scc_set_warnings(preview-job-test)
        set_target_properties(preview-job-test PROPERTIES FOLDER tools)
        add_test(NAME preview_job_surge COMMAND preview-job-test "${SCC_SURGE_CLAP}"
            "${SCC_SURGE_DATA}/patches_factory/Pads/Bell Pad.fxp")
        add_test(NAME surge_clap_preset COMMAND scc-test-host ${SCC_CLAP}
            --plugin clap org.surge-synth-team.surge-xt "${SCC_SURGE_CLAP}"
            --preset "${SCC_SURGE_DATA}/patches_factory/Basses/Attacky.fxp"
            --out "${SCC_OUT}/surge_clap.wav" --save "${SCC_OUT}/surge_clap.state")
        add_test(NAME surge_clap_restore COMMAND scc-test-host ${SCC_CLAP}
            --load "${SCC_OUT}/surge_clap.state" --out "${SCC_OUT}/surge_clap_restored.wav")
        set_tests_properties(surge_clap_restore PROPERTIES DEPENDS surge_clap_preset)
        # a slot of Chameleon reaches the synth's parameter, and the mapping comes back with the state
        add_test(NAME surge_clap_params COMMAND scc-test-host ${SCC_CLAP}
            --load "${SCC_OUT}/surge_clap.state" --params --set-param 3 0.25 --out "${SCC_OUT}/surge_clap_params.wav")
        set_tests_properties(surge_clap_params PROPERTIES DEPENDS surge_clap_preset)
    endif()
    if(SCC_ODIN_VST3)
        add_test(NAME odin_vst3_init COMMAND scc-test-host ${SCC_CLAP}
            --plugin vst3 ABCDEF019182FAEB574157414F44494E "${SCC_ODIN_VST3}"
            --out "${SCC_OUT}/odin_vst3.wav" --save "${SCC_OUT}/odin_vst3.state")
        add_test(NAME odin_vst3_restore COMMAND scc-test-host ${SCC_CLAP}
            --load "${SCC_OUT}/odin_vst3.state" --out "${SCC_OUT}/odin_vst3_restored.wav")
        set_tests_properties(odin_vst3_restore PROPERTIES DEPENDS odin_vst3_init)
        add_test(NAME odin_vst3_params COMMAND scc-test-host ${SCC_CLAP}
            --load "${SCC_OUT}/odin_vst3.state" --params --set-param 10 0.7 --out "${SCC_OUT}/odin_vst3_params.wav")
        set_tests_properties(odin_vst3_params PROPERTIES DEPENDS odin_vst3_init)
    endif()
endif()
