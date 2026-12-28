cmake_minimum_required(VERSION 3.20)
project(tlou2_coop LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# clang-cl guards only calls inside __try unless it gets /EHa; a bad read right in the block would close the game. MSVC does not need it.
if (WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/EHa>)
endif()

# Linux builds only the game-free part: the core, the relay and the tests that need neither the game nor Windows.
if(NOT WIN32)
    option(COOP_SANITIZE "Build with the address and undefined-behavior sanitizers" OFF)
    if(COOP_SANITIZE)
        add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
        add_link_options(-fsanitize=address,undefined)
    endif()
    find_package(Threads REQUIRED)
endif()

# Game-independent core: protocol, sessions, teleport rules, roster.
add_library(coop_core STATIC
    src/core/protocol.cpp
    src/core/session.cpp
    src/core/teleport.cpp
    src/core/roster.cpp
    src/core/config.cpp
    src/core/relay.cpp
    src/core/lossy_proxy.cpp
)
target_include_directories(coop_core PUBLIC src)
if(WIN32)
    target_link_libraries(coop_core PUBLIC ws2_32)
else()
    target_link_libraries(coop_core PUBLIC Threads::Threads)
endif()

if(WIN32)   # the mod and its loaders

# Finds the game's functions and data in the running version. The rules are built into the DLL, so they always fit it.
set(GAME_VERSION_DATA ${CMAKE_BINARY_DIR}/version_data.cpp)
add_custom_command(OUTPUT ${GAME_VERSION_DATA}
    COMMAND ${CMAKE_COMMAND} -DOUT=${GAME_VERSION_DATA} -DDIR=${CMAKE_SOURCE_DIR}/src/version -P ${CMAKE_SOURCE_DIR}/cmake/embed_rules.cmake
    DEPENDS ${CMAKE_SOURCE_DIR}/src/version/rules.txt ${CMAKE_SOURCE_DIR}/src/version/table.txt ${CMAKE_SOURCE_DIR}/cmake/embed_rules.cmake)
add_library(game_version STATIC src/version/game_version.cpp src/version/resolver.cpp ${GAME_VERSION_DATA})
target_include_directories(game_version PUBLIC src)
target_link_libraries(game_version PRIVATE game_hook)
target_compile_definitions(game_version PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)

# Hooks a function without knowing its first bytes. Zydis (MIT) decodes the instructions.
add_library(game_hook STATIC src/hook/hook.cpp third_party/zydis/Zydis.c)
target_include_directories(game_hook PUBLIC src PRIVATE third_party/zydis)
target_compile_definitions(game_hook PRIVATE ZYDIS_STATIC_BUILD ZYCORE_STATIC_BUILD)

# coop.dll: the co-op runtime, hot-reloaded by the loader.
add_library(coop_mod SHARED
    src/mod/dllmain.cpp
    src/mod/log.cpp
    src/mod/game_bridge.cpp
    src/mod/sigscan.cpp
    src/mod/overlay.cpp
    src/mod/main_thread.cpp
    src/mod/fiber_hook.cpp
    src/mod/hw_watch.cpp
    src/mod/input_inject.cpp
    src/mod/pause_control.cpp
    src/mod/partner_actions.cpp
)
set_target_properties(coop_mod PROPERTIES OUTPUT_NAME "coop")
target_link_options(coop_mod PRIVATE /MAP)
target_compile_definitions(coop_mod PRIVATE UNICODE _UNICODE NOMINMAX)
target_link_libraries(coop_mod PRIVATE coop_core game_version game_hook ole32 user32 gdi32 sapi urlmon wininet)

# version.dll: proxy the game loads from its folder; loads coop.dll.
add_library(coop_loader SHARED
    src/loader/loader.cpp
    src/loader/version_proxy.cpp
)
set_target_properties(coop_loader PROPERTIES OUTPUT_NAME "version")
target_compile_definitions(coop_loader PRIVATE UNICODE _UNICODE NOMINMAX)

# coop_inject.dll + coop_launcher.exe: the same loader, attached to a running game by a
# separate program instead of being loaded by the game.
add_library(coop_inject SHARED src/loader/loader.cpp)
target_compile_definitions(coop_inject PRIVATE UNICODE _UNICODE NOMINMAX)
# fp_launcher.exe (10-20): loads a third-party ASI (TLOU2FirstPerson.asi) into a running game from its own folder,
# so nothing goes into the game folder. Independent of the co-op mod.
add_executable(fp_launcher tools/fp_launcher/fp_launcher.cpp)
target_compile_definitions(fp_launcher PRIVATE UNICODE _UNICODE NOMINMAX)
# TLOU2Viewmodel.dll (10-20): research toward a real first-person weapon viewmodel. Separate from the co-op
# mod; loaded with fp_launcher --asi. Moves player 0's drawn mesh through her GPU skinning matrices.
add_library(tlou2_vm SHARED src/vm/vm_main.cpp src/mod/log.cpp)
set_target_properties(tlou2_vm PROPERTIES OUTPUT_NAME "TLOU2Viewmodel")
target_include_directories(tlou2_vm PRIVATE src)
target_link_libraries(tlou2_vm PRIVATE game_version)
target_compile_definitions(tlou2_vm PRIVATE UNICODE _UNICODE NOMINMAX)
add_executable(coop_launcher src/launcher/launcher.cpp)
target_compile_definitions(coop_launcher PRIVATE UNICODE _UNICODE NOMINMAX)
endif()

enable_testing()
add_executable(coop_tests tests/tests.cpp)
target_link_libraries(coop_tests PRIVATE coop_core)
add_test(NAME coop_tests COMMAND coop_tests)
# Protocol fuzz (2026-10-20): random, truncated and bit-flipped input through every message Read.
add_executable(coop_fuzz tests/fuzz.cpp)
target_link_libraries(coop_fuzz PRIVATE coop_core)
add_test(NAME fuzz COMMAND coop_fuzz 4000)
if(WIN32)   # these test Windows behavior
# Hot-reload code patching (2026-10-20): code swapped under running threads must never tear.
add_executable(coop_patch_race tests/patch_race.cpp)
target_include_directories(coop_patch_race PRIVATE src)
target_compile_definitions(coop_patch_race PRIVATE NOMINMAX)
add_test(NAME patch_race COMMAND coop_patch_race safe 100)
set_tests_properties(patch_race PROPERTIES TIMEOUT 120)

# __try catches bad memory accesses made directly inside it.
add_executable(seh_test tests/seh_test.cpp)
add_test(NAME seh_test COMMAND seh_test)

# The address finder refuses a program that is not the game.
add_executable(version_test tests/version_test.cpp src/mod/log.cpp)
target_link_libraries(version_test PRIVATE game_version)
add_test(NAME version_test COMMAND version_test)
endif()

add_executable(coop_relay tools/relay_main.cpp)
target_link_libraries(coop_relay PRIVATE coop_core)
# Two-process LAN smoke test without the game: host + client on loopback.
if(WIN32)
add_executable(coop_lan_sim tools/lan_sim.cpp)
target_link_libraries(coop_lan_sim PRIVATE coop_core)
endif()
