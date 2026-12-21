cmake_minimum_required(VERSION 3.22)

# Local fork of RouteCapture, BossKibo and WorkKibo (prismatic card limit,
# spent-prismatic shiny handling, Server Chan push). Runs beside the official
# plugins under its own ids. Builds against the staged SDK:
#
#   cmake -S .local/RouteCaptureMod -B .local/RouteCaptureMod/build -G "Visual Studio 18 2026" -A x64 ^
#     -DCabbirdSDK_DIR=%CD%/.build/windows-vs2026/package/sdk/lib/cmake/CabbirdSDK
#   cmake --build .local/RouteCaptureMod/build --config RelWithDebInfo

project(RouteCaptureMod LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "RouteCaptureMod targets Windows x64")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(CabbirdSDK CONFIG REQUIRED)

get_filename_component(CABBIRD_REPO "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(NLOHMANN_JSON_INCLUDE_DIR "${CABBIRD_REPO}/.build/windows-vs2026/_deps/nlohmann_json-src/include"
    CACHE PATH "Directory holding nlohmann/json.hpp")
if(NOT EXISTS "${NLOHMANN_JSON_INCLUDE_DIR}/nlohmann/json.hpp")
    message(FATAL_ERROR "nlohmann/json.hpp not found under ${NLOHMANN_JSON_INCLUDE_DIR}; build the main preset first")
endif()

set(route_root "${CMAKE_CURRENT_SOURCE_DIR}/plugins/RouteCapture")
set(route_common
    "${route_root}/common/src/kibo_points.cpp"
    "${route_root}/common/src/managed.cpp"
    "${route_root}/common/src/teleport.cpp")
set(embed_script "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedRouteCaptureSources.cmake")

function(route_capture_mod_setup target)
    # plugin_support is header-only and not part of the installed SDK.
    target_include_directories(${target} PRIVATE
        "${CABBIRD_REPO}/include" "${NLOHMANN_JSON_INCLUDE_DIR}"
        "${route_root}" "${route_root}/common/include"
        "${CMAKE_CURRENT_BINARY_DIR}/generated/RouteCapture")
    target_link_libraries(${target} PRIVATE advapi32 winhttp)
    target_compile_options(${target} PRIVATE /utf-8)
endfunction()

cabbird_add_plugin(RouteCaptureMod
    SOURCES plugins/RouteCapture/plugin.cpp ${route_common}
    MANIFEST plugins/RouteCapture/manifest.json
    PACKAGE_NAME RouteCaptureMod
    NO_RELEASE)
route_capture_mod_setup(RouteCaptureMod)
file(GLOB route_assets CONFIGURE_DEPENDS "${route_root}/assets/data/*.tsv")
set(route_header "${CMAKE_CURRENT_BINARY_DIR}/generated/RouteCapture/azur/embedded_data.hpp")
add_custom_command(OUTPUT "${route_header}"
    COMMAND "${CMAKE_COMMAND}" "-DSOURCE_DIR=${route_root}/assets/data" "-DOUTPUT=${route_header}" -P "${embed_script}"
    DEPENDS ${route_assets} "${embed_script}"
    VERBATIM)
target_sources(RouteCaptureMod PRIVATE "${route_header}")

cabbird_add_plugin(WorkKiboMod
    SOURCES plugins/WorkKibo/plugin.cpp ${route_common}
    MANIFEST plugins/WorkKibo/manifest.json
    PACKAGE_NAME WorkKiboMod
    NO_RELEASE)
route_capture_mod_setup(WorkKiboMod)
target_include_directories(WorkKiboMod PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated/WorkKibo")
set(work_directory "${CMAKE_CURRENT_SOURCE_DIR}/plugins/WorkKibo/assets/data")
file(GLOB work_assets CONFIGURE_DEPENDS "${work_directory}/*.tsv")
set(work_header "${CMAKE_CURRENT_BINARY_DIR}/generated/WorkKibo/azur/work_data.hpp")
add_custom_command(OUTPUT "${work_header}"
    COMMAND "${CMAKE_COMMAND}" "-DSOURCE_DIR=${work_directory}" "-DOUTPUT=${work_header}" "-DNAMESPACE=work_sources"
        -P "${embed_script}"
    DEPENDS ${work_assets} "${embed_script}"
    VERBATIM)
target_sources(WorkKiboMod PRIVATE "${work_header}")
# One target generates the shared header; the others wait for it.
add_dependencies(WorkKiboMod RouteCaptureMod)

cabbird_add_plugin(BossKiboMod
    SOURCES plugins/BossKibo/plugin.cpp ${route_common}
    MANIFEST plugins/BossKibo/manifest.json
    PACKAGE_NAME BossKiboMod
    NO_RELEASE)
route_capture_mod_setup(BossKiboMod)
add_dependencies(BossKiboMod RouteCaptureMod)
