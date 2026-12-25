# SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Host-side test harness for mqtt_gw.cpp's PURE security helpers (T19):
#   - mqtt_topic_ok    (F3-T19): reject wildcard / control / overlong PUBLISH
#                                topic names.
#   - redact_userinfo  (F4-T19): strip mqtt://user:pass@host credentials
#                                before logging.
#
# mqtt_gw.cpp itself links esp-mqtt + esp_crt_bundle + FreeRTOS + esp_timer
# + metrics and cannot build on the host, and a whole-TU #include would need
# a large stub surface (the entire esp_mqtt_client_* API, esp_event, the
# timer/queue/semaphore/task primitives). So — following the zap_store
# test/host precedent — these tests MIRROR the two helpers' EXACT logic
# (each clearly marked "mirror of mqtt_gw.cpp:<fn> — keep in sync") and
# pin them as a security regression. If the source drifts from what is
# asserted here, this test is the canary.
#
# Build with plain cmake (no IDF):
#   export PATH=/usr/bin:$PATH
#   cmake -B build -S . && cmake --build build && ctest --test-dir build
cmake_minimum_required(VERSION 3.16)
project(mqtt_gw_host_tests CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_executable(mqtt_gw_helpers_host_test
    test_mqtt_gw_helpers.cpp
)

target_compile_options(mqtt_gw_helpers_host_test PRIVATE -Wall -Wextra -Werror)

# Characterization matrix: root-topic module (get/set/format), is_secure
# scheme gate, mqtt_gw_publish topic-prefixing/routing, and the QoS clamp.
add_executable(mqtt_gw_matrix_host_test
    test_mqtt_gw_matrix.cpp
)

target_compile_options(mqtt_gw_matrix_host_test PRIVATE -Wall -Wextra -Werror)

# mqtt_gw_url.h: the broker URL the status shows, and an echo of it (review 2026-10-24, LOW review M6).
add_executable(mqtt_gw_url_host_test
    test_mqtt_gw_url.cpp
)
target_include_directories(mqtt_gw_url_host_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../include)
target_compile_options(mqtt_gw_url_host_test PRIVATE -Wall -Wextra -Werror)

# The real mqtt_gw.cpp over a fake esp-mqtt client and brokers (mqtt_gw_host.h).
set(COMPONENTS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../..)
add_executable(mqtt_gw_client_host_test
    test_mqtt_gw_client.cpp
)
set_source_files_properties(test_mqtt_gw_client.cpp PROPERTIES
    OBJECT_DEPENDS ${COMPONENTS_DIR}/mqtt_gw/mqtt_gw.cpp)
target_include_directories(mqtt_gw_client_host_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/ha_bridge/test/host/stubs   # freertos/queue.h
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/zap_common/include
    ${COMPONENTS_DIR}/zap_tls/include
    ${COMPONENTS_DIR}/metrics/include
    ${COMPONENTS_DIR}/zap_store/test/host/stubs
)
# IDF builds without the first of the two; with the logs compiled out some helpers have no caller.
target_compile_options(mqtt_gw_client_host_test PRIVATE -Wall -Wextra -Werror -Wno-unused-parameter
    -Wno-unused-function -fsanitize=address,undefined)
target_link_options(mqtt_gw_client_host_test PRIVATE -fsanitize=address,undefined)

enable_testing()
add_test(NAME mqtt_gw_helpers_host COMMAND mqtt_gw_helpers_host_test)
add_test(NAME mqtt_gw_matrix_host  COMMAND mqtt_gw_matrix_host_test)
add_test(NAME mqtt_gw_url_host     COMMAND mqtt_gw_url_host_test)
add_test(NAME mqtt_gw_client_host  COMMAND mqtt_gw_client_host_test)
