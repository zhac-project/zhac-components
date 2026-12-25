# SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Host tests for ha_discovery.cpp, the pure half of ha_bridge. No IDF:
#   export PATH=/usr/bin:$PATH
#   cmake -B build -S . && cmake --build build && ctest --test-dir build
cmake_minimum_required(VERSION 3.16)
project(ha_bridge_host_tests CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(COMPONENTS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../..)

add_executable(ha_discovery_host_test
    test_ha_discovery.cpp
    ${COMPONENTS_DIR}/ha_bridge/ha_discovery.cpp
)
target_include_directories(ha_discovery_host_test PRIVATE
    ${COMPONENTS_DIR}/ha_bridge/include
    ${COMPONENTS_DIR}/arduinojson/src
    ${COMPONENTS_DIR}/zap_common/include
)
target_compile_options(ha_discovery_host_test PRIVATE -Wall -Wextra -Werror)

enable_testing()
add_test(NAME ha_discovery COMMAND ha_discovery_host_test)

# ha_bridge_on_mqtt_rx(), cut out of ha_bridge.cpp (IDF-bound as a whole) at build time, so the test
# always runs the current code: an empty or stale slice fails to compile or to pass.
set(HA_BRIDGE_CPP ${COMPONENTS_DIR}/ha_bridge/ha_bridge.cpp)
set(RX_SLICE ${CMAKE_CURRENT_BINARY_DIR}/on_mqtt_rx.inc)
add_custom_command(
    OUTPUT ${RX_SLICE}
    COMMAND sh -c "sed -n -e '/^bool ha_bridge_on_mqtt_rx/,/^}/p' -e '/^void handle_command(/,/^}/p' \"$0\" > \"$1\"" ${HA_BRIDGE_CPP} ${RX_SLICE}
    DEPENDS ${HA_BRIDGE_CPP}
    VERBATIM)
add_executable(ha_command_rx_host_test
    test_command_rx.cpp
    ${RX_SLICE}
    ${COMPONENTS_DIR}/ha_bridge/ha_discovery.cpp
)
target_include_directories(ha_command_rx_host_test PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}
    ${COMPONENTS_DIR}/ha_bridge/include
    ${COMPONENTS_DIR}/arduinojson/src
    ${COMPONENTS_DIR}/zap_common/include
)
target_compile_options(ha_command_rx_host_test PRIVATE -Wall -Wextra -Werror)
add_test(NAME ha_command_rx COMMAND ha_command_rx_host_test)

# The device availability topic's state machine (research 2026-11-18 B7): struct Published and the functions that
# set it, cut out of ha_bridge.cpp at build time like the RX slice above.
set(AV_SLICE ${CMAKE_CURRENT_BINARY_DIR}/availability.inc)
add_custom_command(
    OUTPUT ${AV_SLICE}
    COMMAND sh -c "sed -n -e '/^struct Published {/,/^};/p' -e '/^void set_availability(/,/^}/p' -e '/^void sync_availability(/,/^}/p' -e '/^void set_online(/,/^}/p' -e '/^void tick_availability(/,/^}/p' -e '/^void ha_bridge_publish_state(/,/^}/p' \"$0\" > \"$1\"" ${HA_BRIDGE_CPP} ${AV_SLICE}
    DEPENDS ${HA_BRIDGE_CPP}
    VERBATIM)
add_executable(ha_availability_host_test test_availability.cpp ${AV_SLICE})
target_include_directories(ha_availability_host_test PRIVATE ${CMAKE_CURRENT_BINARY_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../../include
    ${COMPONENTS_DIR}/zap_common/include ${COMPONENTS_DIR}/arduinojson/src)
target_compile_options(ha_availability_host_test PRIVATE -Wall -Wextra -Werror)
add_test(NAME ha_availability COMMAND ha_availability_host_test)

# publish_attrs() and its PSRAM JSON allocator, cut out of ha_bridge.cpp at build time like the slices above: a
# 255-key device's attrs document lives in PSRAM, and a parse that runs out of memory publishes nothing.
set(PA_SLICE ${CMAKE_CURRENT_BINARY_DIR}/publish_attrs.inc)
add_custom_command(
    OUTPUT ${PA_SLICE}
    COMMAND sh -c "sed -n -e '/^struct PsramJson /,/^};/p' -e '/^bool publish_attrs(.*) {$/,/^}/p' \"$0\" > \"$1\"" ${HA_BRIDGE_CPP} ${PA_SLICE}
    DEPENDS ${HA_BRIDGE_CPP}
    VERBATIM)
add_executable(ha_publish_attrs_host_test test_publish_attrs.cpp ${PA_SLICE} ${COMPONENTS_DIR}/ha_bridge/ha_discovery.cpp)
target_include_directories(ha_publish_attrs_host_test PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}
    ${COMPONENTS_DIR}/ha_bridge/include
    ${COMPONENTS_DIR}/arduinojson/src
    ${COMPONENTS_DIR}/zap_common/include
)
target_compile_options(ha_publish_attrs_host_test PRIVATE -Wall -Wextra -Werror)
add_test(NAME ha_publish_attrs COMMAND ha_publish_attrs_host_test)

# publish_value() and the retained-secret clean-up, cut out of ha_bridge.cpp like the slices above, against a fake
# MQTT client and the real ha_discovery.cpp: what the bridge actually publishes (SLS W6-B6 / B7 fix round 1, m-2).
set(PV_SLICE ${CMAKE_CURRENT_BINARY_DIR}/publish_value.inc)
add_custom_command(
    OUTPUT ${PV_SLICE}
    COMMAND sh -c "sed -n -e '/^void clear_secret_topic(/,/^}/p' -e '/^void clear_secret_state(/,/^}/p' -e '/^bool publish_value(/,/^}/p' \"$0\" > \"$1\"" ${HA_BRIDGE_CPP} ${PV_SLICE}
    DEPENDS ${HA_BRIDGE_CPP}
    VERBATIM)
add_executable(ha_publish_value_host_test test_publish_value.cpp ${PV_SLICE} ${COMPONENTS_DIR}/ha_bridge/ha_discovery.cpp)
target_include_directories(ha_publish_value_host_test PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}
    ${COMPONENTS_DIR}/ha_bridge/include
    ${COMPONENTS_DIR}/arduinojson/src
    ${COMPONENTS_DIR}/zap_common/include
)
target_compile_options(ha_publish_value_host_test PRIVATE -Wall -Wextra -Werror)
add_test(NAME ha_publish_value COMMAND ha_publish_value_host_test)

# The configs a device's earlier pass published and a later one no longer produces (task C8): publish_device, the
# per-device lists it keeps in NVS and removal, cut out of ha_bridge.cpp like the slices above and run against the
# real ha_discovery.cpp.
set(LO_SLICE ${CMAKE_CURRENT_BINARY_DIR}/leftovers.inc)
add_custom_command(
    OUTPUT ${LO_SLICE}
    COMMAND sh -c "sed -n -e '/^constexpr .*kList/p' -e '/^void retract_topics(/,/^}/p' -e '/^void retract_device(/,/^}/p' -e '/^struct Collect {/,/^};/p' -e '/^void emit_config(/,/^}/p' -e '/^void list_key(/,/^}/p' -e '/^int load_list(/,/^}/p' -e '/^void store_list(/,/^}/p' -e '/^void clear_leftovers(/,/^}/p' -e '/^void publish_device(/,/^}/p' -e '/^void remove_device(/,/^}/p' \"$0\" > \"$1\"" ${HA_BRIDGE_CPP} ${LO_SLICE}
    DEPENDS ${HA_BRIDGE_CPP}
    VERBATIM)
add_executable(ha_leftovers_host_test test_leftovers.cpp ${LO_SLICE} ${COMPONENTS_DIR}/ha_bridge/ha_discovery.cpp)
target_include_directories(ha_leftovers_host_test PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}
    ${COMPONENTS_DIR}/ha_bridge/include
    ${COMPONENTS_DIR}/arduinojson/src
    ${COMPONENTS_DIR}/zap_common/include
)
target_compile_options(ha_leftovers_host_test PRIVATE -Wall -Wextra -Werror)
add_test(NAME ha_leftovers COMMAND ha_leftovers_host_test)

# The whole bridge, task included: ha_bridge.cpp itself over a fake MQTT client, broker, NVS and queue.
add_executable(ha_bridge_task_host_test test_bridge_task.cpp ${COMPONENTS_DIR}/ha_bridge/ha_discovery.cpp)
set_source_files_properties(test_bridge_task.cpp PROPERTIES OBJECT_DEPENDS ${HA_BRIDGE_CPP})
target_include_directories(ha_bridge_task_host_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/zap_store/test/host/stubs
    ${COMPONENTS_DIR}/zap_store/include
    ${COMPONENTS_DIR}/ha_bridge/include
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/arduinojson/src
    ${COMPONENTS_DIR}/zap_common/include
)
target_compile_options(ha_bridge_task_host_test PRIVATE -Wall -Wextra -Werror -fsanitize=address,undefined)
target_link_options(ha_bridge_task_host_test PRIVATE -fsanitize=address,undefined)
add_test(NAME ha_bridge_task COMMAND ha_bridge_task_host_test)
