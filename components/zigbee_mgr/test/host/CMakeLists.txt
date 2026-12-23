# SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Host tests of zigbee_mgr: the REAL sources over the real event_bus, zap_store
# and device_shadow, with zhc_adapter stubbed (stubs/zhc_adapter_stub.cpp).
#   cmake -B build -S . && cmake --build build && ctest --test-dir build
cmake_minimum_required(VERSION 3.16)
project(zigbee_mgr_host_tests CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(COMPONENTS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../..)

# zigbee_diagnostics.cpp parses the ZCL header with embedded-zhc's zhc::parse_zcl_header (src/zcl/header.cpp, which zhc_adapter
# compiles into the firmware). The root: $EMBEDDED_ZHC_PATH, else the sibling checkout (as in the zhc_adapter host CMake).
if(DEFINED ENV{EMBEDDED_ZHC_PATH})
    set(EZHC_ROOT $ENV{EMBEDDED_ZHC_PATH})
else()
    get_filename_component(EZHC_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../embedded-zhc ABSOLUTE)
endif()

set(ZIGBEE_MGR_SRCS
    ${COMPONENTS_DIR}/zigbee_mgr/zigbee_interview_utils.cpp
    ${COMPONENTS_DIR}/zigbee_mgr/zigbee_identity.cpp
    ${COMPONENTS_DIR}/zigbee_mgr/zigbee_configure_queue.cpp
    ${COMPONENTS_DIR}/zigbee_mgr/zcl_seq.cpp
    ${COMPONENTS_DIR}/zigbee_mgr/zhc_shadow_bridge.cpp
    ${COMPONENTS_DIR}/zigbee_mgr/zigbee_pool.cpp
    ${COMPONENTS_DIR}/zigbee_mgr/zigbee_diagnostics.cpp
)

set(SUPPORT_SRCS
    ${COMPONENTS_DIR}/event_bus/event_bus.cpp
    ${COMPONENTS_DIR}/zap_store/zap_store.cpp
    ${COMPONENTS_DIR}/zap_store/zap_store_flush.cpp
    ${COMPONENTS_DIR}/device_shadow/device_shadow.cpp
    ${COMPONENTS_DIR}/device_shadow/shadow_pipeline.cpp
)

add_executable(zigbee_mgr_host_test
    test_zigbee_mgr.cpp
    stubs/zhc_adapter_stub.cpp
    stubs/nvs_stub.cpp
    stubs/nvs_u8_stub.cpp
    stubs/zap_store_platform_stub.cpp
    ${EZHC_ROOT}/src/zcl/header.cpp
    ${ZIGBEE_MGR_SRCS}
    ${SUPPORT_SRCS}
)

target_include_directories(zigbee_mgr_host_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs         # esp_*/freertos/nvs/esp_random shims — win first
    ${COMPONENTS_DIR}/zigbee_mgr/include
    ${COMPONENTS_DIR}/zhc_adapter/include      # REAL zhc_adapter.h (impl stubbed)
    ${EZHC_ROOT}/include                       # zhc/zcl/header.hpp (zigbee_diagnostics.cpp)
    ${COMPONENTS_DIR}/device_shadow/include
    ${COMPONENTS_DIR}/event_bus/include
    ${COMPONENTS_DIR}/zap_store/include
    ${COMPONENTS_DIR}/zap_common/include        # REAL task_stacks.h (kZb*), zap_common.h, zcl_attribute.h
)

target_compile_options(zigbee_mgr_host_test PRIVATE -Wall -Wextra -Werror)

# The linked-in PRODUCTION translation units carry patterns the ESP-IDF
# component build tolerates (it does not enable -Wextra) but host g++ -Wextra
# flags. We must NOT modify production code to satisfy a host-only lint, so a
# minimal set of relaxations is scoped to those TUs ONLY (the test file + stubs
# stay under the full -Wall -Wextra -Werror above). Each is a host-build
# artifact, not a real code smell:
#   -Wno-unused-parameter          mandatory-but-unused FreeRTOS task / AREQ
#                                  callback params (`void* arg`, `const MtFrame&`).
#   -Wno-unused-variable /         variables computed only to feed ESP_LOGx() —
#   -Wno-unused-but-set-variable   those macros are no-ops in the host esp_log
#                                  shim, so the values look unused here.
#   -include cstddef               zigbee_mgr.h uses bare `size_t`; the ESP-IDF
#                                  toolchain exposes ::size_t via <cstdint>,
#                                  host libstdc++ does not — force-include it
#                                  rather than edit the header.
set_source_files_properties(
    ${ZIGBEE_MGR_SRCS}
    ${SUPPORT_SRCS}
    TARGET_DIRECTORY zigbee_mgr_host_test
    PROPERTIES COMPILE_OPTIONS
        "-Wno-unused-parameter;-Wno-unused-variable;-Wno-unused-but-set-variable;-include;cstddef"
)

enable_testing()
add_test(NAME zigbee_mgr_host COMMAND zigbee_mgr_host_test)
