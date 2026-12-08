cmake_minimum_required(VERSION 3.16)
project(playos-update-fetch C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Canonical IPC client/framing from playos-init (same tree), like playos-net.
set(PLAYOS_IPC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../playos-init/ipc"
    CACHE PATH "Path to the canonical IPC sources")

add_executable(playos-update-fetch
    main.c
    ${PLAYOS_IPC_DIR}/ipc_framing.c
    ${PLAYOS_IPC_DIR}/ipc_client.c
)

target_include_directories(playos-update-fetch PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${PLAYOS_IPC_DIR}
)

find_package(CURL REQUIRED)
target_link_libraries(playos-update-fetch PRIVATE CURL::libcurl)

install(TARGETS playos-update-fetch RUNTIME DESTINATION bin)
