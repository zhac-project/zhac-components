# SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Host tests for mqtt_gw.cpp. All but the URL one compile the real file, over a
# fake esp-mqtt client and brokers (mqtt_gw_host.h).
#
# Build with plain cmake (no IDF):
#   export PATH=/usr/bin:$PATH
#   cmake -B build -S . && cmake --build build && ctest --test-dir build
cmake_minimum_required(VERSION 3.16)
project(mqtt_gw_host_tests CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# mqtt_gw_url.h: the broker URL the status shows, and an echo of it (review 2026-10-24, LOW review M6).
add_executable(mqtt_gw_url_host_test
    test_mqtt_gw_url.cpp
)
target_include_directories(mqtt_gw_url_host_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../include)
target_compile_options(mqtt_gw_url_host_test PRIVATE -Wall -Wextra -Werror)

set(COMPONENTS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../..)
foreach(t helpers matrix client)
    add_executable(mqtt_gw_${t}_host_test test_mqtt_gw_${t}.cpp)
    target_include_directories(mqtt_gw_${t}_host_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/stubs
        ${COMPONENTS_DIR}/ha_bridge/test/host/stubs   # freertos/queue.h
        ${COMPONENTS_DIR}/mqtt_gw/include
        ${COMPONENTS_DIR}/zap_common/include
        ${COMPONENTS_DIR}/zap_tls/include
        ${COMPONENTS_DIR}/metrics/include
        ${COMPONENTS_DIR}/zap_store/test/host/stubs
    )
    # IDF builds without the first of the two; with the logs compiled out some helpers have no caller.
    target_compile_options(mqtt_gw_${t}_host_test PRIVATE -Wall -Wextra -Werror -Wno-unused-parameter
        -Wno-unused-function -fsanitize=address,undefined)
    target_link_options(mqtt_gw_${t}_host_test PRIVATE -fsanitize=address,undefined)
endforeach()

enable_testing()
add_test(NAME mqtt_gw_helpers_host COMMAND mqtt_gw_helpers_host_test)
add_test(NAME mqtt_gw_matrix_host  COMMAND mqtt_gw_matrix_host_test)
add_test(NAME mqtt_gw_url_host     COMMAND mqtt_gw_url_host_test)
add_test(NAME mqtt_gw_client_host  COMMAND mqtt_gw_client_host_test)
