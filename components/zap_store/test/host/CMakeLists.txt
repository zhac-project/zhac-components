# SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Host tests for zap_store: the real zap_store.cpp + zap_store_flush.cpp over an
# in-memory NVS stub (stubs/nvs_stub.cpp) and minimal esp/FreeRTOS shims.
#
# Build with plain cmake (no IDF):
#   cmake -B build -S . && cmake --build build && ctest --test-dir build
cmake_minimum_required(VERSION 3.16)
project(zap_store_host_tests CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(COMPONENTS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../..)

add_executable(zap_store_matrix_host_test
    test_zap_store_matrix.cpp
    stubs/nvs_stub.cpp
    ${COMPONENTS_DIR}/zap_store/zap_store.cpp
    ${COMPONENTS_DIR}/zap_store/zap_store_flush.cpp
)

target_include_directories(zap_store_matrix_host_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/zap_store/include
    ${COMPONENTS_DIR}/zap_common/include
)

target_compile_options(zap_store_matrix_host_test PRIVATE -Wall -Wextra -Werror)

enable_testing()
add_test(NAME zap_store_matrix_host COMMAND zap_store_matrix_host_test)
