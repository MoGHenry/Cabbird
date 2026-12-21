cmake_minimum_required(VERSION 3.22)

# Local fork of RarityScan with a planned sweep route. Builds against the SDK
# staged by `build.cmd package` and the main build's dependency sources.
#
#   cmake -S .local/RarityScanFast -B .local/RarityScanFast/build ^
#     -DCabbirdSDK_DIR=%CD%/.build/windows-vs2022/package/sdk/lib/cmake/CabbirdSDK
#   cmake --build .local/RarityScanFast/build --config RelWithDebInfo

project(RarityScanFast LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "RarityScanFast targets Windows x64")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(CabbirdSDK CONFIG REQUIRED)

get_filename_component(CABBIRD_REPO "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(NLOHMANN_JSON_INCLUDE_DIR "${CABBIRD_REPO}/.build/windows-vs2022/_deps/nlohmann_json-src/include"
    CACHE PATH "Directory holding nlohmann/json.hpp")
if(NOT EXISTS "${NLOHMANN_JSON_INCLUDE_DIR}/nlohmann/json.hpp")
    message(FATAL_ERROR "nlohmann/json.hpp not found under ${NLOHMANN_JSON_INCLUDE_DIR}; build the main preset first")
endif()

cabbird_add_plugin(RarityScanFast
    SOURCES plugin.cpp pet_catch.cpp prescan.cpp
    MANIFEST manifest.json
    PACKAGE_NAME RarityScanFast
    NO_RELEASE)
# plugin_support is header-only and not part of the installed SDK.
target_include_directories(RarityScanFast PRIVATE "${CABBIRD_REPO}/include" "${NLOHMANN_JSON_INCLUDE_DIR}")
# Same exception model as the official target: the scan unwinds managed roots after an SEH fault.
get_target_property(rarity_scan_fast_options RarityScanFast COMPILE_OPTIONS)
list(REMOVE_ITEM rarity_scan_fast_options /EHsc)
set_property(TARGET RarityScanFast PROPERTY COMPILE_OPTIONS "${rarity_scan_fast_options}")
target_compile_options(RarityScanFast PRIVATE /utf-8 /EHa)
