# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Tommy McLeroy. Part of cps2recomp.

cmake_minimum_required(VERSION 3.28)
project(cps2recomp LANGUAGES C CXX)
if (WIN32)
    enable_language(RC)
    file(TO_CMAKE_PATH "${CMAKE_SOURCE_DIR}/assets/RnG2.ico" RUNANDGUN_ICON)
    set(RUNANDGUN_ICON_RC "${CMAKE_CURRENT_BINARY_DIR}/runandgun_icon.rc")
    file(WRITE "${RUNANDGUN_ICON_RC}" "IDI_ICON1 ICON \"${RUNANDGUN_ICON}\"\n")
endif ()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif ()

# The release's version (VERSION): online play's two copies must have the same (port/netplay.cpp)
file(STRINGS "${CMAKE_SOURCE_DIR}/VERSION" RECOMP_VERSION LIMIT_COUNT 1)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/VERSION")

# Game selection: the game id names a directory under games/ and the generated code under work/
set(GAME "rungun2" CACHE STRING "Game id (directory under games/)")
set(GAME_DIR "${CMAKE_SOURCE_DIR}/games/${GAME}" CACHE PATH "The game's directory (game.cfg, src/)")
set(WORK_DIR "${CMAKE_SOURCE_DIR}/work/${GAME}" CACHE PATH "Generated code directory")

# (-DRECOMP_STATIC=ON, Windows: SDL3, zlib and the compiler's runtime linked into the program, so that it runs with
# nothing beside it: one file to hand to someone else, who has no MinGW-w64 installed)
option(RECOMP_STATIC "Link SDL3, zlib and the compiler's runtime in, so the program needs no DLLs" OFF)

# (F8 experimental: RIFE interpolation through ncnn. OFF by default: the stable build does not
# touch ncnn at all. Enable with -DRG_RIFE=ON -DRG_NCNN_DIR=<ncnn install prefix> (see docs))
option(RG_RIFE "Experimental RIFE interpolation through ncnn (CPU inference)" OFF)
set(RG_NCNN_DIR "" CACHE PATH "ncnn install prefix (lib/cmake/ncnn) for RG_RIFE")

# (macOS: 3.4.16 or later. 3.4.14's Metal GPU device takes a frame's fence still being worked on for one signalled, so
# after the first frames every picture is skipped and the window stays black while the game runs and sounds)
if (APPLE)
    find_package(SDL3 3.4.16 REQUIRED CONFIG)
else ()
    find_package(SDL3 REQUIRED CONFIG)
endif ()
if (RECOMP_STATIC)
    set(ZLIB_USE_STATIC_LIBS ON) # (FindZLIB: the .a rather than the .dll.a beside it)
endif ()
find_package(ZLIB REQUIRED)

# Translated game code: work/<game>/gen/native_*.cpp, written by tools/recomp.py.
# Without it the game still builds and runs everything in the interpreter.
file(GLOB GEN_SOURCES CONFIGURE_DEPENDS "${WORK_DIR}/gen/native_*.cpp")
if (GEN_SOURCES)
    message(STATUS "cps2recomp: ${GAME}: translated code found in ${WORK_DIR}/gen")
else ()
    message(STATUS "cps2recomp: ${GAME}: no translated code yet (interpreter only)")
    set(GEN_SOURCES runtime/no_blocks.cpp)
endif ()

# The sound driver translated: work/<game>/gen/z80_*.cpp, written by tools/recompz80.py
file(GLOB GEN_Z80_SOURCES CONFIGURE_DEPENDS "${WORK_DIR}/gen/z80_*.cpp")
if (NOT GEN_Z80_SOURCES)
    set(GEN_Z80_SOURCES runtime/no_z80_blocks.cpp)
endif ()

set(MACHINE_SOURCES
    video/video.cpp video/native.cpp video/native_render.cpp
    sound/z80.cpp sound/qsound.cpp sound/driver.cpp sound/okim6295.cpp third_party/ymfm_opm.cpp
    machine/m68k.cpp machine/machine.cpp machine/rungun_fx.cpp machine/cps1_sound.cpp machine/sound_board.cpp machine/soundtrack.cpp machine/eeprom.cpp machine/romset.cpp machine/cps2crypt.cpp machine/kabuki.cpp machine/tms57002.cpp machine/tms57002_ops.cpp
    runtime/recomp.cpp runtime/recomp_z80.cpp
)
# The game's own sources (features, routines replaced by hand-written C++); without any, nothing is added
file(GLOB GAME_SOURCES CONFIGURE_DEPENDS "${GAME_DIR}/src/*.cpp")
# ... and those of the games it shares sources with (game.cfg's "sources": another game made from the same program,
# whose sources name its places as At(0x...); the game's own family.h, in its folder, says where they are in it)
file(STRINGS "${GAME_DIR}/game.cfg" GAME_SHARES REGEX "^sources[ \t]*=")
if (GAME_SHARES)
    string(REGEX REPLACE "^sources[ \t]*=[ \t]*" "" GAME_SHARES "${GAME_SHARES}")
    separate_arguments(GAME_SHARES)
    foreach (other ${GAME_SHARES})
        file(GLOB shared CONFIGURE_DEPENDS "${GAME_DIR}/../${other}/src/*.cpp")
        list(APPEND GAME_SOURCES ${shared})
        list(APPEND GAME_INCLUDES "${GAME_DIR}/../${other}/src") # (for the game's own sources, which use them)
        message(STATUS "cps2recomp: ${GAME}: the sources of ${other} too")
    endforeach ()
endif ()
if (NOT GAME_SOURCES)
    set(GAME_SOURCES runtime/no_game.cpp)
endif ()
# (recomp-common/: the code the recomp ports share, a copy of recomp-common's; tools/sync-common.sh)
set(PORT_SOURCES port/main.cpp port/gpu_picture.cpp port/frontend_sdl.cpp port/present.cpp port/shading.cpp port/zoom.cpp port/menu.cpp port/hud.cpp port/touch.cpp port/soundtrack.cpp port/netplay.cpp recomp-common/launcher/src/online.cpp recomp-common/launcher/src/run_program.cpp port/decoders.cpp recomp-common/menu.cpp recomp-common/settings.cpp port/shared_options.cpp runtime/game.cpp runtime/board.cpp video/lifts.cpp runtime/spare.cpp runtime/guest.cpp fight/frames.cpp fight/training.cpp fight/colours.cpp fight/colour_editor.cpp fight/battle.cpp fight/court.cpp fight/alternative.cpp fight/session.cpp fight/tag.cpp fight/marvel.cpp fight/guest_stages.cpp model/model.cpp ${GAME_SOURCES})

if (RG_RIFE)
    # (the experimental RIFE glue, port/rife_interp.cpp, compiled only here)
    set(PORT_SOURCES ${PORT_SOURCES} port/rife_interp.cpp)
    find_package(ncnn REQUIRED CONFIG PATHS ${RG_NCNN_DIR} NO_DEFAULT_PATH)
endif ()
# (the sound files' decoders, third_party/, are other projects' code, compiled as they are)
set_source_files_properties(port/decoders.cpp PROPERTIES COMPILE_OPTIONS "-w")
# (ymfm's published YM2151 implementation for the classic CPS-1 sound board)
set_source_files_properties(third_party/ymfm_opm.cpp PROPERTIES COMPILE_OPTIONS "-w")

# The game on cps2recomp's machine (machine/); classic CPS-1 uses the credited ymfm YM2151 library.
add_executable(${GAME} ${PORT_SOURCES} ${MACHINE_SOURCES} ${GEN_SOURCES} ${GEN_Z80_SOURCES})
if (WIN32 AND EXISTS "${RUNANDGUN_ICON}")
    target_sources(${GAME} PRIVATE "${RUNANDGUN_ICON_RC}")
endif ()
# The check build ('make check-blocks'): the same, with every translated block run beside the interpreter
# and compared (runtime/recomp.cpp)
add_executable(${GAME}-check EXCLUDE_FROM_ALL ${PORT_SOURCES} ${MACHINE_SOURCES} ${GEN_SOURCES} ${GEN_Z80_SOURCES})
target_compile_definitions(${GAME}-check PRIVATE CPS2RECOMP_CHECK)
# (on Windows the game is a windowed program: no console window opens beside it, whether the launcher starts it
# or a double click does)
    if (WIN32)
        set_target_properties(${GAME} PROPERTIES WIN32_EXECUTABLE ON)
    endif ()
foreach (target ${GAME} ${GAME}-check)
    target_include_directories(${target} PRIVATE runtime port machine fight model "${WORK_DIR}/gen" "${GAME_DIR}" ${GAME_INCLUDES})
    if (RECOMP_STATIC AND WIN32 AND TARGET SDL3::SDL3-static)
        # (the .a files, and the compiler's runtime with them: no SDL3.dll, zlib1.dll, libstdc++-6.dll... beside it)
        target_link_libraries(${target} PRIVATE SDL3::SDL3-static ZLIB::ZLIB)
        target_link_options(${target} PRIVATE -static -static-libgcc -static-libstdc++)
    else ()
        target_link_libraries(${target} PRIVATE SDL3::SDL3 ZLIB::ZLIB)
    endif ()
    if (RG_RIFE)
        target_compile_definitions(${target} PRIVATE RG_RIFE_ENABLED=1)
        target_link_libraries(${target} PRIVATE ncnn)
    endif ()
    if (APPLE)
        target_link_libraries(${target} PRIVATE "-framework AppKit")
    endif ()
    if (WIN32)
        target_link_libraries(${target} PRIVATE ws2_32 iphlpapi comctl32) # (online play's socket, and this machine's addresses, common controls)
    endif ()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-unused-label -Wno-unused-variable -Wno-parentheses-equality)
    # (a char is signed, as on x86 and Apple's ARM, also on Linux ARM64, whose own is unsigned: every build does the
    # same sums)
    target_compile_options(${target} PRIVATE -fsigned-char)
    target_compile_definitions(${target} PRIVATE RECOMP_VERSION="${RECOMP_VERSION}")
endforeach ()
