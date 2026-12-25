cmake_minimum_required(VERSION 3.16)

if(NOT PYTHON)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(PYTHON "${Python3_EXECUTABLE}")
endif()

# Mario Kart DS local play needs the same narrowly patched raw-802.11 driver as
# the existing Download Play sender. Keep this target separate from the watch
# image while the protocol is being validated against real captures.
execute_process(
    COMMAND "${PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/../sender/prepare_driver.py"
            "$ENV{IDF_PATH}" "${CMAKE_BINARY_DIR}/driver/esp_wifi"
            COMMAND_ERROR_IS_FATAL ANY)
set(EXTRA_COMPONENT_DIRS "${CMAKE_BINARY_DIR}/driver/esp_wifi")
set(COMPONENTS main esp_psram)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(tailswatch_mkds_bot)

if(IDF_TOOLCHAIN STREQUAL "clang")
    target_compile_options(mbedcrypto PRIVATE -fno-vectorize -fno-slp-vectorize)
else()
    target_compile_options(mbedcrypto PRIVATE -fno-tree-vectorize -fno-tree-slp-vectorize)
endif()
