# Third-party code of SampleCloud Chameleon.
#
#   VST3 SDK      steinbergmedia/vst3sdk (MIT since 3.8), fetched at configure time; used both to host
#                 VST3 plugins and, through clap-wrapper, to build Chameleon's own .vst3
#   clap-wrapper  free-audio/clap-wrapper (MIT), fetched at configure time; it downloads the CLAP SDK (MIT)
#   Dear ImGui    ocornut/imgui (MIT), fetched at configure time; target scc_imgui with this OS' backends
#   samplecloud   samplecloud-cpp (MIT), the sample.cloud API client; it fetches nlohmann/json (MIT)
#   miniz         richgel999/miniz (MIT), zlib streams of presets that are compressed (.ff2preset)
#   cpp-httplib   yhirose/cpp-httplib (MIT), the HTTP server of the MCP server (localhost only)
#
# Offline builds: FETCHCONTENT_SOURCE_DIR_VST3SDK / _CLAP-WRAPPER / _IMGUI / _SAMPLECLOUD / _MINIZ / _HTTPLIB pointing at
# local checkouts, CLAP_SDK_ROOT, and CLAP_WRAPPER_DOWNLOAD_DEPENDENCIES=OFF.

include_guard(GLOBAL)
include(FetchContent)

# --- VST3 SDK (the same tree for hosting and for clap-wrapper) ---
FetchContent_Declare(vst3sdk
    GIT_REPOSITORY https://github.com/steinbergmedia/vst3sdk.git
    GIT_TAG v3.8.0_build_66
    GIT_SHALLOW TRUE
    GIT_SUBMODULES base public.sdk pluginterfaces cmake
    SOURCE_SUBDIR no-cmake) # sources only: the SDK's own CMake project is not built
FetchContent_MakeAvailable(vst3sdk)
set(VST3_SDK_ROOT "${vst3sdk_SOURCE_DIR}" CACHE PATH "VST3 SDK" FORCE)
set(SCC_VST3 "${VST3_SDK_ROOT}")

# --- clap-wrapper (+ CLAP SDK) ---
set(CLAP_WRAPPER_DOWNLOAD_DEPENDENCIES ON CACHE BOOL "Download the CLAP SDK at configure time")
set(CLAP_WRAPPER_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CLAP_WRAPPER_CXX_STANDARD 17)
FetchContent_Declare(clap-wrapper
    GIT_REPOSITORY https://github.com/free-audio/clap-wrapper.git
    GIT_TAG v0.18.0
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(clap-wrapper)

# --- samplecloud-cpp (+ nlohmann/json) ---
FetchContent_Declare(samplecloud
    GIT_REPOSITORY https://github.com/agorka2000-droid/samplecloud-cpp.git
    GIT_TAG 0a944e29abb0bbe4988d63654ebb0940f928564a)
FetchContent_MakeAvailable(samplecloud)

# --- miniz (the amalgamated release: miniz.c + miniz.h) ---
FetchContent_Declare(miniz
    URL https://github.com/richgel999/miniz/releases/download/3.0.2/miniz-3.0.2.zip
    URL_HASH SHA256=ada38db0b703a56d3dd6d57bf84a9c5d664921d870d8fea4db153979fb5332c5
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_SUBDIR no-cmake) # sources only
FetchContent_MakeAvailable(miniz)
add_library(scc_miniz STATIC ${miniz_SOURCE_DIR}/miniz.c)
target_include_directories(scc_miniz PUBLIC ${miniz_SOURCE_DIR})
target_compile_definitions(scc_miniz PUBLIC MINIZ_NO_ZLIB_COMPATIBLE_NAMES MINIZ_NO_ARCHIVE_APIS MINIZ_NO_STDIO MINIZ_NO_TIME)

# --- cpp-httplib (one header; the MCP server's HTTP on localhost, no TLS) ---
FetchContent_Declare(httplib
    URL https://github.com/yhirose/cpp-httplib/archive/refs/tags/v0.63.0.tar.gz
    URL_HASH SHA256=44ab42e16926e95f7641d286bc90d739ab1c16886114d7cc5bc7a9f905c5edf8
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_SUBDIR no-cmake) # the header only
FetchContent_MakeAvailable(httplib)
add_library(scc_httplib INTERFACE)
target_include_directories(scc_httplib SYSTEM INTERFACE ${httplib_SOURCE_DIR})
if(WIN32)
    target_link_libraries(scc_httplib INTERFACE ws2_32)
endif()

# --- Dear ImGui ---
FetchContent_Declare(imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG v1.91.9b
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(imgui)

add_library(scc_imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp)
target_include_directories(scc_imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
target_compile_features(scc_imgui PUBLIC cxx_std_17)
if(WIN32)
    target_sources(scc_imgui PRIVATE
        ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp)
    target_link_libraries(scc_imgui PUBLIC d3d11 dxgi d3dcompiler dwmapi)
elseif(APPLE)
    # Metal renderer only: the editor's own NSView feeds the input (src/mac/editor_window_mac.mm).
    # imgui_impl_osx is left out because its app-wide event monitor is not safe inside a plugin host.
    set(_scc_metal ${imgui_SOURCE_DIR}/backends/imgui_impl_metal.mm)
    target_sources(scc_imgui PRIVATE ${_scc_metal})
    # Objective-C class names are process-wide: give the backend's classes names of our own, so that
    # another plugin with its own copy of Dear ImGui in the same host cannot collide with them.
    string(REPLACE "." "_" SCC_OBJC_SUFFIX "${PROJECT_VERSION}")
    set_source_files_properties(${_scc_metal} PROPERTIES COMPILE_DEFINITIONS
        "MetalBuffer=SCC_MetalBuffer_${SCC_OBJC_SUFFIX};FramebufferDescriptor=SCC_FramebufferDescriptor_${SCC_OBJC_SUFFIX};MetalContext=SCC_MetalContext_${SCC_OBJC_SUFFIX}")
    target_compile_options(scc_imgui PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
    target_link_libraries(scc_imgui PUBLIC "-framework Metal" "-framework QuartzCore" "-framework Foundation")
endif()

# --- VST3 SDK libraries for hosting ---
# scc_vst3_hosting: the SDK's host helpers. Linked everywhere the host code runs.
add_library(scc_vst3_hosting STATIC
    ${SCC_VST3}/public.sdk/source/vst/hosting/connectionproxy.cpp
    ${SCC_VST3}/public.sdk/source/vst/hosting/eventlist.cpp
    ${SCC_VST3}/public.sdk/source/vst/hosting/hostclasses.cpp
    ${SCC_VST3}/public.sdk/source/vst/hosting/module.cpp
    ${SCC_VST3}/public.sdk/source/vst/hosting/parameterchanges.cpp
    ${SCC_VST3}/public.sdk/source/vst/hosting/pluginterfacesupport.cpp
    ${SCC_VST3}/public.sdk/source/vst/hosting/plugprovider.cpp
    ${SCC_VST3}/public.sdk/source/vst/hosting/processdata.cpp
    ${SCC_VST3}/public.sdk/source/vst/vstpresetfile.cpp)
if(WIN32)
    target_sources(scc_vst3_hosting PRIVATE ${SCC_VST3}/public.sdk/source/vst/hosting/module_win32.cpp)
elseif(APPLE)
    target_sources(scc_vst3_hosting PRIVATE ${SCC_VST3}/public.sdk/source/vst/hosting/module_mac.mm)
    set_source_files_properties(${SCC_VST3}/public.sdk/source/vst/hosting/module_mac.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
    target_link_libraries(scc_vst3_hosting PUBLIC "-framework Cocoa" "-framework CoreFoundation")
else()
    target_sources(scc_vst3_hosting PRIVATE ${SCC_VST3}/public.sdk/source/vst/hosting/module_linux.cpp)
endif()
target_include_directories(scc_vst3_hosting PUBLIC ${SCC_VST3})
target_compile_options(scc_vst3_hosting PUBLIC $<IF:$<CONFIG:Debug>,-DDEVELOPMENT=1,-DRELEASE=1>)
target_compile_features(scc_vst3_hosting PUBLIC cxx_std_17)
set_target_properties(scc_vst3_hosting PROPERTIES UNITY_BUILD FALSE)

# scc_vst3_base: the SDK's base library, as clap-wrapper's base-sdk-vst3 has it but without the
# plugin-side entry points (DllMain, GetPluginFactory). For the tools and Chameleon's .clap; the
# .vst3 gets these from base-sdk-vst3, which clap-wrapper links into it.
file(GLOB SCC_VST3_BASE_SOURCES
    ${SCC_VST3}/base/source/*.cpp
    ${SCC_VST3}/base/thread/source/*.cpp
    ${SCC_VST3}/public.sdk/source/common/*.cpp
    ${SCC_VST3}/pluginterfaces/base/*.cpp)
add_library(scc_vst3_base STATIC ${SCC_VST3_BASE_SOURCES}
    ${SCC_VST3}/public.sdk/source/vst/vstinitiids.cpp
    ${SCC_VST3}/public.sdk/source/vst/utility/stringconvert.cpp)
target_include_directories(scc_vst3_base PUBLIC ${SCC_VST3})
target_compile_options(scc_vst3_base PUBLIC $<IF:$<CONFIG:Debug>,-DDEVELOPMENT=1,-DRELEASE=1>)
target_compile_features(scc_vst3_base PUBLIC cxx_std_17)
set_target_properties(scc_vst3_base PROPERTIES UNITY_BUILD FALSE)
if(APPLE)
    # The SDK's thread checker on macOS is an .mm the glob above leaves out. The hosting classes
    # need it; clap-wrapper's base library of the .vst3 lacks it too (CMakeLists.txt links it there).
    add_library(scc_vst3_threadchecker STATIC ${SCC_VST3}/public.sdk/source/common/threadchecker_mac.mm)
    target_include_directories(scc_vst3_threadchecker PUBLIC ${SCC_VST3})
    target_compile_options(scc_vst3_threadchecker PRIVATE -fobjc-arc $<IF:$<CONFIG:Debug>,-DDEVELOPMENT=1,-DRELEASE=1>)
    target_link_libraries(scc_vst3_threadchecker PUBLIC "-framework Foundation")
    target_link_libraries(scc_vst3_base PUBLIC scc_vst3_threadchecker "-framework CoreFoundation" "-framework Foundation")
endif()

foreach(t scc_imgui scc_miniz scc_vst3_hosting scc_vst3_base scc_vst3_threadchecker samplecloud nlohmann_json)
    if(TARGET ${t})
        get_target_property(type ${t} TYPE)
        if(NOT type STREQUAL "INTERFACE_LIBRARY")
            set_target_properties(${t} PROPERTIES FOLDER external)
        endif()
    endif()
endforeach()
