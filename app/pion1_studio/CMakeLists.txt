# PION/1 Studio -- the desktop editor (FLTK + SDL2).
#
# Build scaffolds:
#   Linux   ./scripts/build-linux.sh     (or cmake -B build && cmake --build build)
#   macOS   ./scripts/build-macos.sh     (FLTK + SDL2 via Homebrew)
#   Windows ./scripts/build-windows.bat  (vcpkg: fltk sdl2, MSVC generator)
#
# Dependencies are found via CMake config packages when available
# (vcpkg/Homebrew install them that way), falling back to pkg-config
# and fltk-config on Linux.

cmake_minimum_required(VERSION 3.16)
project(pion1_studio C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The firmware's DSP, compiled exactly as the host test suite does: the
# preview *is* the firmware's sound, not a re-implementation.
get_filename_component(PION1_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

set(PION1_DSP_SOURCES
    ${PION1_ROOT}/src/dsp/dac.c
    ${PION1_ROOT}/src/dsp/fdn.c
    ${PION1_ROOT}/src/dsp/sine_amp.c
    ${PION1_ROOT}/src/dsp/resample.c
    ${PION1_ROOT}/src/synth.c
    ${PION1_ROOT}/src/synth_table.c
)

add_library(pion1_dsp STATIC ${PION1_DSP_SOURCES})
target_include_directories(pion1_dsp PUBLIC
    ${PION1_ROOT}/src
    ${PION1_ROOT}/src/dsp
)
# libm is a separate library on Unix only; MSVC's maths is in its CRT and
# there is no m.lib to link.
if(NOT MSVC)
    target_link_libraries(pion1_dsp PUBLIC m)
endif()

# ---- FLTK ----
# Prefer fltk-config on POSIX: Debian's FLTKConfig.cmake leaves
# ${DEB_HOST_MULTIARCH} unexpanded and fails; vcpkg/Homebrew config
# packages are fine and are used on Windows/macOS.
if(WIN32 OR APPLE)
    find_package(FLTK REQUIRED)
else()
    find_program(FLTK_CONFIG fltk-config)
    if(FLTK_CONFIG)
        execute_process(COMMAND ${FLTK_CONFIG} --cxxflags
                        OUTPUT_VARIABLE FLTK_CXXFLAGS OUTPUT_STRIP_TRAILING_WHITESPACE)
        execute_process(COMMAND ${FLTK_CONFIG} --ldstaticflags
                        OUTPUT_VARIABLE FLTK_LDFLAGS OUTPUT_STRIP_TRAILING_WHITESPACE)
        separate_arguments(FLTK_CXXFLAGS)
        separate_arguments(FLTK_LDFLAGS)
        set(FLTK_LINK_LIBS ${FLTK_LDFLAGS})
    else()
        find_package(FLTK REQUIRED)
    endif()
endif()

# ---- SDL2 ----
find_package(SDL2 QUIET)
if(NOT SDL2_FOUND)
    find_package(PkgConfig QUIET)
    if(PKG_CONFIG_FOUND)
        pkg_check_modules(SDL2 REQUIRED sdl2)
    else()
        message(FATAL_ERROR "SDL2 not found.  Install libsdl2-dev, sdl2 (Homebrew) "
                            "or vcpkg sdl2.")
    endif()
endif()

# ---- the app ----
set(APP_SOURCES
    src/main.cpp
    src/gui.cpp
    src/model.c
    src/audio.c
    src/analog.c
    src/transport.c
)

if(WIN32)
    list(APPEND APP_SOURCES src/transport_win32.c)
else()
    list(APPEND APP_SOURCES src/transport_posix.c)
endif()

if(WIN32)
    add_executable(pion1_studio WIN32 ${APP_SOURCES})
else()
    add_executable(pion1_studio ${APP_SOURCES})
endif()

target_include_directories(pion1_studio PRIVATE src ${FLTK_INCLUDE_DIR})

# SDL.h renames main() to SDL_main on Windows and expects SDL2main's
# WinMain to call it; FLTK already provides a WinMain that calls main().
# Keep main() as main, and call SDL_SetMainReady() before SDL_Init.
target_compile_definitions(pion1_studio PRIVATE SDL_MAIN_HANDLED)

if(FLTK_FOUND AND NOT FLTK_CONFIG)
    target_link_libraries(pion1_studio PRIVATE ${FLTK_LIBRARIES})
else()
    target_compile_options(pion1_studio PRIVATE ${FLTK_CXXFLAGS})
    target_link_libraries(pion1_studio PRIVATE ${FLTK_LINK_LIBS})
endif()

if(TARGET SDL2::SDL2)
    target_link_libraries(pion1_studio PRIVATE SDL2::SDL2)
else()
    target_include_directories(pion1_studio PRIVATE ${SDL2_INCLUDE_DIRS})
    target_link_libraries(pion1_studio PRIVATE ${SDL2_LIBRARIES})
endif()

target_link_libraries(pion1_studio PRIVATE pion1_dsp)

if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(pion1_studio PRIVATE Threads::Threads)
endif()
