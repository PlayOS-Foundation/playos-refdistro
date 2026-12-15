cmake_minimum_required(VERSION 3.18)
project(playos-raylib-game C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# The PlayOS SDK supplies both libraries for all three profiles. The device
# build scripts read PLAYOS_SDK from the environment; the desktop script passes
# PLAYOS_PLATFORM_API_DIR and RAYLIB_DIR explicitly.
set(PLAYOS_SDK "$ENV{PLAYOS_SDK}" CACHE PATH "PlayOS SDK root")
set(PLAYOS_PLATFORM_API_DIR "${PLAYOS_SDK}" CACHE PATH "playos-platform-api tree (SDK by default)")
set(RAYLIB_DIR "" CACHE PATH "raylib tree (SDK by default)")

find_path(PLAYOS_INCLUDE_DIR playos/playos.h
    HINTS "${PLAYOS_PLATFORM_API_DIR}/include"
          "${PLAYOS_PLATFORM_API_DIR}/install/include"
          "${PLAYOS_SDK}/include"
    REQUIRED)

find_library(PLAYOS_LIB playos
    HINTS "${PLAYOS_PLATFORM_API_DIR}/build"
          "${PLAYOS_PLATFORM_API_DIR}/install/lib"
          "${PLAYOS_PLATFORM_API_DIR}/lib"
          "${PLAYOS_SDK}/lib"
    REQUIRED)

find_path(RAYLIB_INCLUDE_DIR raylib.h
    HINTS "${RAYLIB_DIR}/include"
          "${PLAYOS_SDK}/include"
    REQUIRED)

find_library(RAYLIB_LIB raylib
    HINTS "${RAYLIB_DIR}/lib"
          "${RAYLIB_DIR}/src"
          "${PLAYOS_SDK}/lib"
    REQUIRED)

add_executable(game src/main.c)
target_include_directories(game PRIVATE ${PLAYOS_INCLUDE_DIR} ${RAYLIB_INCLUDE_DIR})
target_compile_options(game PRIVATE -Wall -Wextra)
target_link_libraries(game PRIVATE ${PLAYOS_LIB} ${RAYLIB_LIB} m)

# The manifest references "bin/game" relative to the installed game directory.
set_target_properties(game PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
