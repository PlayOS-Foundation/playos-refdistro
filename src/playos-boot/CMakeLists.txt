cmake_minimum_required(VERSION 3.13)
project(playos-boot C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Host test only. The EFI binary itself is built by the Buildroot package
# (br2-external/package/playos-boot) against gnu-efi.
option(BUILD_TESTS "Build host unit tests" ON)
if(BUILD_TESTS)
    enable_testing()
    add_executable(test_logic tests/test_logic.c boot_logic.c)
    target_include_directories(test_logic PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(test_logic PRIVATE -Wall -Wextra)
    add_test(NAME playos-boot-logic COMMAND test_logic)
endif()
