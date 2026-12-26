cmake_minimum_required(VERSION 3.16)
project(playos-bt C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

# The canonical IPC framing/server sources live in playos-init/ipc. A local
# Buildroot site is copied into output/.../build, so the package .mk passes this
# path explicitly rather than relying on a relative default.
set(PLAYOS_IPC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../playos-init/ipc"
    CACHE PATH "Path to the canonical IPC sources (ipc.h, ipc_framing.c, ipc_client.c, ipc_server.c)")

# The daemon talks to the private D-Bus (libdbus-1). On a host without dbus
# development files only the protocol tests are built.
# dbus installs its headers under usr/include/dbus-1.0 (so dbus/dbus.h works
# with -I.../dbus-1.0). Buildroot keeps the sysroot headers in staging.
find_path(DBUS_INCLUDE_DIR dbus/dbus.h PATH_SUFFIXES dbus-1.0)
# dbus-arch-deps.h is generated into <libdir>/dbus-1.0/include in the sysroot.
find_path(DBUS_ARCH_INCLUDE_DIR dbus/dbus-arch-deps.h
    PATH_SUFFIXES dbus-1.0/include lib/dbus-1.0/include usr/lib/dbus-1.0/include)
find_library(DBUS_LIBRARY NAMES dbus-1)

if(DBUS_INCLUDE_DIR AND DBUS_ARCH_INCLUDE_DIR AND DBUS_LIBRARY)
    add_executable(playos-bt
        src/main.c
        src/bt_json.c
        ${PLAYOS_IPC_DIR}/ipc_framing.c
        ${PLAYOS_IPC_DIR}/ipc_client.c
        ${PLAYOS_IPC_DIR}/ipc_server.c
    )

    target_include_directories(playos-bt PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${PLAYOS_IPC_DIR}
        ${DBUS_INCLUDE_DIR}
        ${DBUS_ARCH_INCLUDE_DIR}
    )
    target_link_libraries(playos-bt PRIVATE ${DBUS_LIBRARY})
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(playos-bt PRIVATE -Wall -Wextra)
    endif()

    install(TARGETS playos-bt RUNTIME DESTINATION bin)
else()
    message(STATUS "dbus-1 not found — building tests only")
endif()

# ── Host tests ──────────────────────────────────────────────────────
# Only the protocol/validation layer: it has no D-Bus dependency, so it can be
# exercised without a radio or a bus (Sprint 99).
option(BUILD_TESTS "Build host tests" ON)

if(BUILD_TESTS)
    enable_testing()

    add_executable(test_bt_json
        tests/host/test_bt_json.c
        src/bt_json.c
    )
    target_include_directories(test_bt_json PRIVATE include)
    target_compile_options(test_bt_json PRIVATE -Wall -Wextra)
    add_test(NAME bt_json COMMAND test_bt_json)
endif()
