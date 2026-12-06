# SampleCloud Chameleon: a plugin that hosts the synth a sample.cloud preset is for, loads it and
# applies the preset. Native CLAP; VST3 through clap-wrapper.
#
# Targets:
#   scc_host                 hosting CLAP and VST3 plugins (static)
#   scc-scan                 lists the plugins of one module; Chameleon runs it out of process
#   scc-render               hosts one plugin, applies a preset, renders a WAV (tests)

cmake_minimum_required(VERSION 3.21)
set(CMAKE_OSX_DEPLOYMENT_TARGET "10.15" CACHE STRING "Minimum macOS version")
project(SampleCloudChameleon VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set_property(GLOBAL PROPERTY USE_FOLDERS ON)
# Static MSVC runtime: the plugin needs no VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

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
    src/host/fxp.cpp
    src/host/fxp.h
    src/host/hosted_plugin.cpp
    src/host/hosted_plugin.h
    src/host/juce_state.cpp
    src/host/juce_state.h
    src/host/module_loader.cpp
    src/host/module_loader.h
    src/host/preset_files.cpp
    src/host/preset_files.h
    src/host/vst3_hosted.cpp)
target_include_directories(scc_host PUBLIC src)
target_link_libraries(scc_host PUBLIC clap PRIVATE scc_vst3_hosting)
if(WIN32)
    target_compile_definitions(scc_host PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
else()
    target_link_libraries(scc_host PRIVATE ${CMAKE_DL_LIBS})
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
