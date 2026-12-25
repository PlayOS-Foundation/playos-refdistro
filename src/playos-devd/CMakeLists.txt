cmake_minimum_required(VERSION 3.13)
project(playos-devd C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

find_library(PLAYOS_LIB playos HINTS
    ${CMAKE_SYSROOT}/usr/lib
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../playos-platform-api/build)
if(NOT PLAYOS_LIB)
    message(FATAL_ERROR "libplayos not found — build playos-platform-api first")
endif()
find_path(PLAYOS_INCLUDE_DIR playos/playos_device.h HINTS
    ${CMAKE_SYSROOT}/usr/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../playos-platform-api/include)
if(NOT PLAYOS_INCLUDE_DIR)
    message(FATAL_ERROR "playos headers not found — build playos-platform-api first")
endif()

set(DEVD_SOURCES
    main.c
    metrics.c
    sha256.c
    third_party/cjson/cJSON.c)

add_executable(playos-devd ${DEVD_SOURCES})
target_include_directories(playos-devd PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cjson
    ${PLAYOS_INCLUDE_DIR})
target_link_libraries(playos-devd PRIVATE ${PLAYOS_LIB})
target_compile_options(playos-devd PRIVATE -Wall -Wextra -Wno-unused-parameter)

install(TARGETS playos-devd RUNTIME DESTINATION sbin)

option(BUILD_TESTS "Build host unit tests" OFF)
if(BUILD_TESTS)
    enable_testing()
    add_executable(test_devd
        tests/test_devd.c
        main.c
        metrics.c
        sha256.c
        third_party/cjson/cJSON.c)
    target_include_directories(test_devd PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cjson
        ${PLAYOS_INCLUDE_DIR})
    target_link_libraries(test_devd PRIVATE ${PLAYOS_LIB})
    target_compile_definitions(test_devd PRIVATE DEVD_NO_MAIN=1)
    target_compile_options(test_devd PRIVATE -Wall -Wextra -Wno-unused-parameter
        -Wno-unused-function -Wno-unused-variable -Wno-format-truncation -Wno-sign-compare)
    add_test(NAME devd-util COMMAND test_devd)
endif()
