# Circuit. scripts/build_circuit.py generates the game's code and then drives this file.
cmake_minimum_required(VERSION 3.20)
project(circuit LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/..)

set(GAME ${CMAKE_SOURCE_DIR}/games/acff)
set(GENERATED ${GAME}/src/lifted)
set(ASSETS ${CMAKE_BINARY_DIR}/generated)

# The runtime's per-call diagnostics cost more than some of the functions they watch.
add_compile_definitions(PSPRECOMP_AOT_PRODUCTION_FASTPATHS=1 PSPRECOMP_AOT_ASSUME_NO_WRITE_WATCH=1)
if(NOT MSVC)
    # The PSP never fuses a multiply and an add into one rounding.
    add_compile_options(-march=x86-64-v2 -ffp-contract=off -ffile-prefix-map=${CMAKE_SOURCE_DIR}/=)
endif()

add_subdirectory(engine EXCLUDE_FROM_ALL)

find_package(SDL3 3.4 REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavcodec libavutil)
find_program(GLSLC glslc REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

file(GLOB SHADERS CONFIGURE_DEPENDS ${GAME}/port/shaders/*)
set(ASSET_FILES ${ASSETS}/ge_vert_spv.h ${ASSETS}/ge_frag_spv.h ${ASSETS}/probe_vert_spv.h ${ASSETS}/probe_frag_spv.h ${ASSETS}/settings_catalog.h ${ASSETS}/embedded.h ${ASSETS}/circuit.ico)
add_custom_command(
    OUTPUT ${ASSET_FILES}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/gen_assets.py ${GLSLC} ${ASSETS}
    DEPENDS scripts/gen_assets.py launcher/settings.json assets/icon.png assets/logo-light.png ${SHADERS}
    COMMENT "Compiling shaders and the settings catalog")

file(GLOB LIFTED CONFIGURE_DEPENDS ${GENERATED}/*.cpp)
if(NOT LIFTED)
    message(FATAL_ERROR "Nothing lifted yet, run scripts/build_circuit.py lift first")
endif()
add_library(game OBJECT ${LIFTED})
target_link_libraries(game PRIVATE psprecomp_core)
if(NOT MSVC)
    target_compile_options(game PRIVATE -O2 -w)
endif()

file(READ ${GAME}/game.json GAME_JSON)
string(JSON ACFF_SHA256 GET ${GAME_JSON} executable_sha256)
string(JSON CIRCUIT_VERSION GET ${GAME_JSON} version)

file(GLOB PORT CONFIGURE_DEPENDS ${GAME}/port/*.cpp)
add_executable(circuit ${PORT} ${ASSET_FILES} $<TARGET_OBJECTS:game>)
target_include_directories(circuit PRIVATE ${ASSETS} third_party)
target_compile_definitions(circuit PRIVATE ACFF_SHA256="${ACFF_SHA256}" CIRCUIT_VERSION="${CIRCUIT_VERSION}")
target_link_libraries(circuit PRIVATE psprecomp_core SDL3::SDL3 PkgConfig::FFMPEG)
if(NOT MSVC)
    target_compile_options(circuit PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra>)
endif()
if(MINGW)
    enable_language(RC)
    target_sources(circuit PRIVATE ${GAME}/port/circuit.rc)
    set_source_files_properties(${GAME}/port/circuit.rc PROPERTIES OBJECT_DEPENDS "${ASSETS}/circuit.ico;${GAME}/port/circuit.manifest")
    set_target_properties(circuit PROPERTIES WIN32_EXECUTABLE ON)
    # The game's functions call each other deeply, and Windows gives the main thread far less stack than the 8 MB Linux does.
    target_link_options(circuit PRIVATE -static -Wl,--stack,16777216)
endif()
