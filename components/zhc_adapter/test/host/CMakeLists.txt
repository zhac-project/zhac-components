# SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Host tests for the ESP-free parts of zhc_adapter. Plain cmake, no IDF:
#   cmake -B build -S . && cmake --build build && ctest --test-dir build
# The registry-size test (exposes_size, below) builds all of embedded-zhc's definitions, about an hour at -j2:
# off by default, on with -DZHAC_ADAPTER_REGISTRY_TEST=ON. Run it at the end of a parity round.
cmake_minimum_required(VERSION 3.16)
project(zhc_adapter_host_tests CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
enable_testing()

add_executable(wake_queue_host_test
    test_wake_queue.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/wake_queue.cpp
)
target_include_directories(wake_queue_host_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
target_compile_options(wake_queue_host_test PRIVATE -Wall -Wextra -Werror)
add_test(NAME wake_queue COMMAND wake_queue_host_test)

add_executable(meter_poll_host_test
    test_meter_poll.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/meter_poll.cpp
)
target_include_directories(meter_poll_host_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
target_compile_options(meter_poll_host_test PRIVATE -Wall -Wextra -Werror)
add_test(NAME meter_poll COMMAND meter_poll_host_test)

add_executable(attr_store_host_test test_attr_store.cpp)
target_include_directories(attr_store_host_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
target_compile_options(attr_store_host_test PRIVATE -Wall -Wextra -Werror)
add_test(NAME attr_store COMMAND attr_store_host_test)

add_executable(readback_queue_host_test test_readback_queue.cpp)
target_include_directories(readback_queue_host_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
target_compile_options(readback_queue_host_test PRIVATE -Wall -Wextra -Werror)
add_test(NAME readback_queue COMMAND readback_queue_host_test)

add_executable(def_memo_host_test test_def_memo.cpp)
target_include_directories(def_memo_host_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
target_compile_options(def_memo_host_test PRIVATE -Wall -Wextra -Werror)
add_test(NAME def_memo COMMAND def_memo_host_test)

add_executable(tuya_mcu_host_test test_tuya_mcu.cpp)
target_include_directories(tuya_mcu_host_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../zap_common/include)
target_compile_options(tuya_mcu_host_test PRIVATE -Wall -Wextra -Werror)
add_test(NAME tuya_mcu COMMAND tuya_mcu_host_test)

# zhc_adapter.cpp's glue, cut out at build time against the real meter_poll.cpp: fire_shadow_updates (the shadow
# bridge's report, review 2026-11-19 P3 #1) and the availability ping's zhac_adapter_try_decode, MeterLock,
# ping_heard and ping_quiet_device (research 2026-11-18 B7, review P3 #3/#4), no_supplement (the registry
# definitions that get no fallback supplement; round 2026-12-07 C5), tuya_query_endpoint (the configure-time
# dataQuery), on_row_endpoints (a bind / report row with endpoint 0), the exposes / gang lists against stand-in
# lookups (a supplement must not hide a datapoint map's rows; review 2026-12-08), the labels' lookup with the kept applicationVersion (zhac_adapter_resolve_labels, app_version_of; Task 40 review I1), the support level's definition lookup (zhac_adapter_support; R4), and the kept meter pairs' bridges
# (attr_*: RAM on the decode path, one blob write per changed device at the wake tick; D2 fix round 1), and the Write
# Attributes Response hook and the RPC task's queue and run (write_rsp_heard, rpc_push, rpc_run; W6-B fix round 3). The
# DispatchResult type comes from embedded-zhc ($EMBEDDED_ZHC_PATH, else the sibling checkout).
set(ZHC_ADAPTER_CPP ${CMAKE_CURRENT_SOURCE_DIR}/../../src/zhc_adapter.cpp)
if(DEFINED ENV{EMBEDDED_ZHC_PATH})
    set(EZHC_ROOT $ENV{EMBEDDED_ZHC_PATH})
else()
    get_filename_component(EZHC_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../embedded-zhc ABSOLUTE)
endif()
set(EZHC_INCLUDE ${EZHC_ROOT}/include)
set(GLUE_SLICE ${CMAKE_CURRENT_BINARY_DIR}/adapter_glue.inc)
add_custom_command(
    OUTPUT ${GLUE_SLICE}
    COMMAND sh -c "sed -n -e '/^void fire_shadow_updates(/,/^}/p' -e '/^extern \"C\" bool zhac_adapter_try_decode(/,/^}/p' -e '/^struct MeterLock {/,/^};/p' -e '/^void ping_heard(uint64_t ieee) {/,/^}/p' -e '/^void ping_quiet_device(/,/^}/p' -e '/^extern \"C\" void zhac_adapter_unreachable(/,/^}/p' -e '/^extern \"C\" void zhac_adapter_heard(/,/^}/p' -e '/^bool configure_cmd_bridge(/,/^}/p' -e '/^bool wall_clock_bridge(/,/^}/p' -e '/^extern \"C\" void zhac_adapter_announced(/,/^}/p' -e '/^extern \"C\" bool zhac_adapter_answers_read(/,/^}/p' -e '/^extern \"C\" void zhac_adapter_replay(/,/^}/p' -e '/^bool no_supplement(/,/^}/p' -e '/^std::uint8_t tuya_query_endpoint(/,/^}/p' -e '/^bool decode_for_def(/,/^}/p' -e '/^extern \"C\" uint8_t zhac_adapter_power_source_override(/,/^}/p' -e '/^int app_version_of(std::uint64_t ieee) {/,/^}/p' -e '/^extern \"C\" bool zhac_adapter_resolve_labels(/,/^}/p' -e '/^extern \"C\" zhac_support_t zhac_adapter_support(/,/^}/p' -e '/^extern \"C\" uint8_t zhac_adapter_power_source_when_unknown(/,/^}/p' -e '/^template <class Send> bool on_row_endpoints(/,/^}/p' -e '/^extern \"C\" size_t zhac_adapter_build_exposes_json(/,/^}/p' -e '/^extern \"C\" size_t zhac_adapter_onoff_gangs(/,/^}/p' -e '/^extern \"C\" bool zhac_adapter_key_is_state(/,/^}/p' -e '/^extern \"C\" int zhac_adapter_key_expose_type(/,/^}/p' -e '/^static const zhc::tuya::TuyaDatapointMap. dp_map_of(/,/^}/p' -e '/^extern \"C\" bool zhac_adapter_key_known(/,/^}/p' -e '/^std::uint32_t clamp_report_change(/,/^}/p' -e '/^struct AttrLock {/,/^};/p' -e '/^constexpr std::uint32_t kAttrRereadMs/p' -e '/^void attr_load_locked(/,/^}/p' -e '/^bool is_pair_read(/,/^}/p' -e '/^bool attr_get_bridge(/,/^}/p' -e '/^void attr_save_bridge(/,/^}/p' -e '/^int attr_endpoints_bridge(/,/^}/p' -e '/^void attr_flush(/,/^}/p' -e '/^std::size_t poll_rows_of(/,/^}/p' -e '/^bool poll_callback(/,/^}/p' -e '/^bool run_poll_row(/,/^}/p' -e '/^bool send_encoded(/,/^}/p' -e '/^void write_rsp_heard(.*{$/,/^}/p' -e '/^zhac_tz::Status rpc_push(/,/^}/p' -e '/^void rpc_run(/,/^}/p' -e '/^void lib_log(/p' -e '/^void hub_ctx(/,/^}/p' -e '/^void format_value(/,/^}/p' -e '/^void log_payload(/,/^}/p' \"$0\" > \"$1\"" ${ZHC_ADAPTER_CPP} ${GLUE_SLICE}
    DEPENDS ${ZHC_ADAPTER_CPP}
    VERBATIM)
add_executable(adapter_glue_host_test
    test_adapter_glue.cpp
    ${GLUE_SLICE}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/meter_poll.cpp
    ${EZHC_ROOT}/src/zcl/header.cpp   # write_rsp_heard: parse_zcl_header
    ${EZHC_ROOT}/src/zcl/decoder.cpp  # decode_for_def: the real decode_frame (Task 20 carry)
    ${EZHC_ROOT}/src/zcl/foundation.cpp
    ${EZHC_ROOT}/src/zcl/tuya_dp.cpp
)
target_include_directories(adapter_glue_host_test PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../zap_common/include   # zhc_adapter.h: ATTR_KEY_MAX
    ${EZHC_INCLUDE}
    ${EZHC_INCLUDE}/..)   # definitions/_generic/_shared.hpp
target_compile_options(adapter_glue_host_test PRIVATE -Wall -Wextra -Werror)
find_package(Threads REQUIRED)
target_link_libraries(adapter_glue_host_test PRIVATE Threads::Threads)   # the device's answer from another task
add_test(NAME adapter_glue COMMAND adapter_glue_host_test)
set_tests_properties(adapter_glue PROPERTIES TIMEOUT 60)   # an 8-bit loop over 300 exposes never ends
# wake_hold and wake_seen, cut out the same way, on the real wake queue: which report ends a held write.
set(WAKE_SLICE ${CMAKE_CURRENT_BINARY_DIR}/wake_glue.inc)
add_custom_command(
    OUTPUT ${WAKE_SLICE}
    COMMAND sh -c "sed -n -e '/^std::uint32_t mark_of(/,/^}/p' -e '/^.. .sent_tsn.: the TSN /,/^}/p' -e '/^void wake_seen(.*{$/,/^}/p' \"$0\" > \"$1\"" ${ZHC_ADAPTER_CPP} ${WAKE_SLICE}
    DEPENDS ${ZHC_ADAPTER_CPP}
    VERBATIM)
add_executable(wake_glue_host_test
    test_wake_glue.cpp
    ${WAKE_SLICE}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/wake_queue.cpp)
target_include_directories(wake_glue_host_test PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../zap_common/include
    ${EZHC_INCLUDE})
target_compile_options(wake_glue_host_test PRIVATE -Wall -Wextra -Werror)
add_test(NAME wake_glue COMMAND wake_glue_host_test)
# One set message (several keys, several frames) through the library's real dispatcher (src/tz_send.hpp, W6-T2).
add_executable(tz_send_host_test
    test_tz_send.cpp
    ${EZHC_ROOT}/src/runtime/dispatch.cpp)
target_include_directories(tz_send_host_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../zap_common/include   # ATTR_KEY_MAX
    ${EZHC_INCLUDE})
target_compile_options(tz_send_host_test PRIVATE -Wall -Wextra -Werror)
add_test(NAME tz_send COMMAND tz_send_host_test)
# RPC jobs on one worker, one frame answered before the next (src/rpc_gate.hpp, W6-B fix rounds 2 and 3).
add_executable(rpc_gate_host_test test_rpc_gate.cpp)
target_include_directories(rpc_gate_host_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
target_compile_options(rpc_gate_host_test PRIVATE -Wall -Wextra -Werror)
target_link_libraries(rpc_gate_host_test PRIVATE Threads::Threads)
add_test(NAME rpc_gate COMMAND rpc_gate_host_test)
# Every RuntimeContext zhc_adapter.cpp builds is filled by hub_ctx (directly or through configure_ctx) within the
# next three lines, so no path misses the wall clock (W5-T2c review: the write path had none).
add_test(NAME ctx_paths COMMAND sh -c "awk '/zhc::RuntimeContext ctx\\{\\};/ { n++; want = NR + 3 } want && NR <= want && /(hub_ctx|configure_ctx)\\(ctx,/ { ok++; want = 0 } END { print ok \"/\" n \" contexts filled by hub_ctx\"; exit !(n > 0 && ok == n) }' \"$0\"" ${ZHC_ADAPTER_CPP})

# Inovelli VZM36 `<key>_2` through the hub's route and tz_send against the library's real definition (W6-B8): only
# that definition and what it links, not the registry.
add_executable(vzm36_route_host_test
    test_vzm36_route.cpp
    ${EZHC_ROOT}/definitions/inovelli/generated/Ino_VZM36.cpp
    ${EZHC_ROOT}/definitions/inovelli/_shared.cpp
    ${EZHC_ROOT}/definitions/inovelli/_effects.cpp
    ${EZHC_ROOT}/definitions/_generic/_shared.cpp
    ${EZHC_ROOT}/definitions/_shared_tables/tables.cpp
    ${EZHC_ROOT}/src/runtime/dispatch.cpp
    ${EZHC_ROOT}/src/runtime/definition_runtime.cpp
    ${EZHC_ROOT}/src/zcl/header.cpp
    ${EZHC_ROOT}/src/zcl/foundation.cpp
    ${EZHC_ROOT}/src/zcl/decoder.cpp
    ${EZHC_ROOT}/src/zcl/tuya_dp.cpp)
# The shared tables (W6-S) hold every definition's tables; keep only the ones this definition uses, as the firmware
# link does.
set_source_files_properties(${EZHC_ROOT}/definitions/_shared_tables/tables.cpp
    TARGET_DIRECTORY vzm36_route_host_test PROPERTIES COMPILE_OPTIONS "-fdata-sections;-Wno-missing-field-initializers")
target_link_options(vzm36_route_host_test PRIVATE -Wl,--gc-sections)
target_include_directories(vzm36_route_host_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../zap_common/include
    ${EZHC_INCLUDE}
    ${EZHC_ROOT})
target_compile_options(vzm36_route_host_test PRIVATE -Wall -Wextra)
add_test(NAME vzm36_route COMMAND vzm36_route_host_test)

# The genTime attributes as herdsman computes them (time_attrs.hpp, C9).
add_executable(time_attrs_host_test test_time_attrs.cpp)
target_include_directories(time_attrs_host_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src ${EZHC_INCLUDE})
target_compile_options(time_attrs_host_test PRIVATE -Wall -Wextra -Werror)
add_test(NAME time_attrs COMMAND time_attrs_host_test)

# The on/off gang selection (src/onoff_gangs.hpp): pure, over embedded-zhc's Expose / EndpointLabel types.
add_executable(onoff_gangs_host_test test_onoff_gangs.cpp)
target_include_directories(onoff_gangs_host_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../zap_common/include
    ${EZHC_INCLUDE})
target_compile_options(onoff_gangs_host_test PRIVATE -Wall -Wextra -Werror)
add_test(NAME onoff_gangs COMMAND onoff_gangs_host_test)

# The supplement a registry definition gets (src/zhc_adapter_fallback.cpp), built against stand-ins for the
# ESP-IDF headers it includes (written below) and for the generic converters (in the test).
# esp_timer: +1 ms per call, so the pool's LRU sees an order.
set(ESP_STUBS ${CMAKE_CURRENT_BINARY_DIR}/esp_stubs)
file(WRITE ${ESP_STUBS}/esp_attr.h "#pragma once\n#define EXT_RAM_BSS_ATTR\n")
file(WRITE ${ESP_STUBS}/esp_log.h "#pragma once\ntemplate <class... A> inline void esp_log_sink(A&&...) {}\n#define ESP_LOGI(...) esp_log_sink(__VA_ARGS__)\n#define ESP_LOGW(...) esp_log_sink(__VA_ARGS__)\n#define ESP_LOGD(...) esp_log_sink(__VA_ARGS__)\n")
file(WRITE ${ESP_STUBS}/esp_timer.h "#pragma once\n#include <cstdint>\ninline std::int64_t esp_timer_get_time() { static std::int64_t t = 0; return t += 1000; }\n")
file(WRITE ${ESP_STUBS}/freertos/FreeRTOS.h "#pragma once\n#define portMAX_DELAY 0xFFFFFFFFu\n")
file(WRITE ${ESP_STUBS}/freertos/semphr.h "#pragma once\nusing SemaphoreHandle_t = void*;\ninline SemaphoreHandle_t xSemaphoreCreateMutex() { return nullptr; }\ninline int xSemaphoreTake(SemaphoreHandle_t, unsigned) { return 1; }\ninline int xSemaphoreGive(SemaphoreHandle_t) { return 1; }\n")
add_executable(fallback_supplement_host_test
    test_fallback_supplement.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/zhc_adapter_fallback.cpp)
target_include_directories(fallback_supplement_host_test PRIVATE
    ${ESP_STUBS}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include                 # zhc_adapter.h: the support types (classify)
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../zap_common/include   # ZapDevice, the housekeeping lists
    ${EZHC_INCLUDE}
    ${EZHC_INCLUDE}/..)   # definitions/_generic/_shared.hpp
target_compile_options(fallback_supplement_host_test PRIVATE -Wall -Wextra -Werror)
add_test(NAME fallback_supplement COMMAND fallback_supplement_host_test)
set_tests_properties(fallback_supplement PROPERTIES TIMEOUT 60)

# Every definition in the hub's merged registry (merge_registries, cut out of zhc_adapter.cpp) through the real exposes
# writer and zhac_adapter_exposes_json (round 2026-12-07 C4): no list cut or dropped, and the largest ones. Links
# embedded-zhc's definitions from EZHC_ROOT; its own ~400 tests stay out of this suite's ctest (CTestCustom.cmake).
# Off by default (C4 fix 1): every build would compile the 6,458 definition files. At a round's end:
#   cmake -B build-registry -S . -DZHAC_ADAPTER_REGISTRY_TEST=ON && cmake --build build-registry -j2 \
#     && ctest --test-dir build-registry -R exposes_size -V
option(ZHAC_ADAPTER_REGISTRY_TEST "Build exposes_size over every embedded-zhc definition (slow)" OFF)
if(ZHAC_ADAPTER_REGISTRY_TEST)
    add_subdirectory(${EZHC_ROOT} ezhc EXCLUDE_FROM_ALL)
    get_property(EZHC_TESTS DIRECTORY ${EZHC_ROOT} PROPERTY TESTS)
    file(WRITE ${CMAKE_BINARY_DIR}/CTestCustom.cmake "set(CTEST_CUSTOM_TESTS_IGNORE ${EZHC_TESTS})\n")
    set(REGISTRY_SLICE ${CMAKE_CURRENT_BINARY_DIR}/adapter_registry.inc)
    add_custom_command(
        OUTPUT ${REGISTRY_SLICE}
        COMMAND sh -c "sed -n -e '/^#include \"zhc.devices.*registr/p' -e '/^constexpr std::size_t kMaxRegistry/,/^std::atomic<bool> g_merged_ready/p' -e '/^void merge_registries() {/,/^}/p' -e '/^static const zhc::tuya::TuyaDatapointMap. dp_map_of(/,/^}/p' -e '/^static std::size_t synth_tuya_exposes(/,/^}/p' -e '/^extern \"C\" size_t zhac_adapter_build_exposes_json(/,/^}/p' -e '/^extern \"C\" char\\* zhac_adapter_exposes_json(/,/^}/p' \"$0\" > \"$1\"" ${ZHC_ADAPTER_CPP} ${REGISTRY_SLICE}
        DEPENDS ${ZHC_ADAPTER_CPP}
        VERBATIM)
    add_executable(exposes_size_host_test test_exposes_size.cpp ${REGISTRY_SLICE})
    target_include_directories(exposes_size_host_test PRIVATE
        ${CMAKE_CURRENT_BINARY_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../../include
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../zap_common/include)
    target_link_libraries(exposes_size_host_test PRIVATE zhc_definitions)
    add_test(NAME exposes_size COMMAND exposes_size_host_test)
    # A real Tuya led_control light through tz_send (W6-T2 fix round 1 I1): z2m's lead keys, one frame set.
    add_executable(led_control_send_host_test test_led_control_send.cpp)
    target_include_directories(led_control_send_host_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../src
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../zap_common/include)
    target_link_libraries(led_control_send_host_test PRIVATE zhc_definitions)
    add_test(NAME led_control_send COMMAND led_control_send_host_test)
    # State + brightness to real lights through tz_send (W6-T2 phase C): the library takes the sibling, the hub voids
    # nothing (z2m light_onoff_brightness; a Tuya datapoint dimmer sends both datapoints).
    add_executable(light_onoff_send_host_test test_light_onoff_send.cpp)
    target_include_directories(light_onoff_send_host_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../src
        ${CMAKE_CURRENT_SOURCE_DIR}/../../../zap_common/include)
    target_link_libraries(light_onoff_send_host_test PRIVATE zhc_definitions)
    add_test(NAME light_onoff_send COMMAND light_onoff_send_host_test)
endif()
