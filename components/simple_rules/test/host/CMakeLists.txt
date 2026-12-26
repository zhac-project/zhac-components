# SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Host-side test harness for simple_rules — builds the real engine +
# event_bus against single-threaded FreeRTOS/ESP shims (see stubs/).
# Separate from test/ (IDF unity app); build with plain cmake:
#   cmake -B build -S . && cmake --build build && ctest --test-dir build
cmake_minimum_required(VERSION 3.16)
project(simple_rules_host_tests CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(COMPONENTS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../..)

add_executable(simple_rules_event_loop_test
    test_event_loop.cpp
    stubs/host_stubs.cpp
    ${COMPONENTS_DIR}/simple_rules/simple_rules.cpp
    ${COMPONENTS_DIR}/simple_rules/dsl_parser.cpp
    ${COMPONENTS_DIR}/simple_rules/expr_eval.cpp
    ${COMPONENTS_DIR}/device_cmd/device_cmd.cpp
    ${COMPONENTS_DIR}/event_bus/event_bus.cpp
)

target_include_directories(simple_rules_event_loop_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/simple_rules/include
    ${COMPONENTS_DIR}/event_bus/include
    ${COMPONENTS_DIR}/rule_store/include
    ${COMPONENTS_DIR}/zap_common/include
    ${COMPONENTS_DIR}/zigbee_mgr/include
    ${COMPONENTS_DIR}/device_shadow/include
    ${COMPONENTS_DIR}/zhc_adapter/include
    ${COMPONENTS_DIR}/device_cmd/include
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/cron_parser/include
)

target_compile_options(simple_rules_event_loop_test PRIVATE -Wall -Wextra -Werror)

# P2-T18: id/capacity/input-integrity regressions (def 1, 4, 5).
add_executable(simple_rules_integrity_test
    test_integrity.cpp
    stubs/host_stubs.cpp
    ${COMPONENTS_DIR}/simple_rules/simple_rules.cpp
    ${COMPONENTS_DIR}/simple_rules/dsl_parser.cpp
    ${COMPONENTS_DIR}/simple_rules/expr_eval.cpp
    ${COMPONENTS_DIR}/device_cmd/device_cmd.cpp
    ${COMPONENTS_DIR}/event_bus/event_bus.cpp
)

target_include_directories(simple_rules_integrity_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/simple_rules/include
    ${COMPONENTS_DIR}/event_bus/include
    ${COMPONENTS_DIR}/rule_store/include
    ${COMPONENTS_DIR}/zap_common/include
    ${COMPONENTS_DIR}/zigbee_mgr/include
    ${COMPONENTS_DIR}/device_shadow/include
    ${COMPONENTS_DIR}/zhc_adapter/include
    ${COMPONENTS_DIR}/device_cmd/include
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/cron_parser/include
)

target_compile_options(simple_rules_integrity_test PRIVATE -Wall -Wextra -Werror)

# Bool-attribute trigger matching (occupancy/contact/water_leak `#attr=1`).
add_executable(simple_rules_bool_match_test
    test_bool_match.cpp
    stubs/host_stubs.cpp
    ${COMPONENTS_DIR}/simple_rules/simple_rules.cpp
    ${COMPONENTS_DIR}/simple_rules/dsl_parser.cpp
    ${COMPONENTS_DIR}/simple_rules/expr_eval.cpp
    ${COMPONENTS_DIR}/device_cmd/device_cmd.cpp
    ${COMPONENTS_DIR}/event_bus/event_bus.cpp
)

target_include_directories(simple_rules_bool_match_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/simple_rules/include
    ${COMPONENTS_DIR}/event_bus/include
    ${COMPONENTS_DIR}/rule_store/include
    ${COMPONENTS_DIR}/zap_common/include
    ${COMPONENTS_DIR}/zigbee_mgr/include
    ${COMPONENTS_DIR}/device_shadow/include
    ${COMPONENTS_DIR}/zhc_adapter/include
    ${COMPONENTS_DIR}/device_cmd/include
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/cron_parser/include
)

target_compile_options(simple_rules_bool_match_test PRIVATE -Wall -Wextra -Werror)

# Rule zigbee.set actions optimistically update the shadow (webui parity).
add_executable(simple_rules_action_shadow_test
    test_action_shadow.cpp
    stubs/host_stubs.cpp
    ${COMPONENTS_DIR}/simple_rules/simple_rules.cpp
    ${COMPONENTS_DIR}/simple_rules/dsl_parser.cpp
    ${COMPONENTS_DIR}/simple_rules/expr_eval.cpp
    ${COMPONENTS_DIR}/device_cmd/device_cmd.cpp
    ${COMPONENTS_DIR}/event_bus/event_bus.cpp
)

target_include_directories(simple_rules_action_shadow_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/simple_rules/include
    ${COMPONENTS_DIR}/event_bus/include
    ${COMPONENTS_DIR}/rule_store/include
    ${COMPONENTS_DIR}/zap_common/include
    ${COMPONENTS_DIR}/zigbee_mgr/include
    ${COMPONENTS_DIR}/device_shadow/include
    ${COMPONENTS_DIR}/zhc_adapter/include
    ${COMPONENTS_DIR}/device_cmd/include
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/cron_parser/include
)

target_compile_options(simple_rules_action_shadow_test PRIVATE -Wall -Wextra -Werror)

# update() preserves enabled state + rejects unknown rule_id (no orphan persist).
add_executable(simple_rules_update_persist_test
    test_update_persist.cpp
    stubs/host_stubs.cpp
    ${COMPONENTS_DIR}/simple_rules/simple_rules.cpp
    ${COMPONENTS_DIR}/simple_rules/dsl_parser.cpp
    ${COMPONENTS_DIR}/simple_rules/expr_eval.cpp
    ${COMPONENTS_DIR}/device_cmd/device_cmd.cpp
    ${COMPONENTS_DIR}/event_bus/event_bus.cpp
)

target_include_directories(simple_rules_update_persist_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/simple_rules/include
    ${COMPONENTS_DIR}/event_bus/include
    ${COMPONENTS_DIR}/rule_store/include
    ${COMPONENTS_DIR}/zap_common/include
    ${COMPONENTS_DIR}/zigbee_mgr/include
    ${COMPONENTS_DIR}/device_shadow/include
    ${COMPONENTS_DIR}/zhc_adapter/include
    ${COMPONENTS_DIR}/device_cmd/include
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/cron_parser/include
)

target_compile_options(simple_rules_update_persist_test PRIVATE -Wall -Wextra -Werror)

# Comprehensive operator × value-type × trigger condition matrix.
add_executable(simple_rules_condition_matrix_test
    test_condition_matrix.cpp
    stubs/host_stubs.cpp
    ${COMPONENTS_DIR}/simple_rules/simple_rules.cpp
    ${COMPONENTS_DIR}/simple_rules/dsl_parser.cpp
    ${COMPONENTS_DIR}/simple_rules/expr_eval.cpp
    ${COMPONENTS_DIR}/device_cmd/device_cmd.cpp
    ${COMPONENTS_DIR}/event_bus/event_bus.cpp
)

target_include_directories(simple_rules_condition_matrix_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/simple_rules/include
    ${COMPONENTS_DIR}/event_bus/include
    ${COMPONENTS_DIR}/rule_store/include
    ${COMPONENTS_DIR}/zap_common/include
    ${COMPONENTS_DIR}/zigbee_mgr/include
    ${COMPONENTS_DIR}/device_shadow/include
    ${COMPONENTS_DIR}/zhc_adapter/include
    ${COMPONENTS_DIR}/device_cmd/include
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/cron_parser/include
)

target_compile_options(simple_rules_condition_matrix_test PRIVATE -Wall -Wextra -Werror)

# Comprehensive action-side coverage (execute_rule: %value%, script, event
# chaining + hop-cut, multi-action, parse rejections, no-op paths).
add_executable(simple_rules_action_matrix_test
    test_action_matrix.cpp
    stubs/host_stubs.cpp
    ${COMPONENTS_DIR}/simple_rules/simple_rules.cpp
    ${COMPONENTS_DIR}/simple_rules/dsl_parser.cpp
    ${COMPONENTS_DIR}/simple_rules/expr_eval.cpp
    ${COMPONENTS_DIR}/device_cmd/device_cmd.cpp
    ${COMPONENTS_DIR}/event_bus/event_bus.cpp
)

target_include_directories(simple_rules_action_matrix_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/simple_rules/include
    ${COMPONENTS_DIR}/event_bus/include
    ${COMPONENTS_DIR}/rule_store/include
    ${COMPONENTS_DIR}/zap_common/include
    ${COMPONENTS_DIR}/zigbee_mgr/include
    ${COMPONENTS_DIR}/device_shadow/include
    ${COMPONENTS_DIR}/zhc_adapter/include
    ${COMPONENTS_DIR}/device_cmd/include
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/cron_parser/include
)

target_compile_options(simple_rules_action_matrix_test PRIVATE -Wall -Wextra -Werror)

# Structural DSL-grammar coverage (ParseResult paths, field limits, trigger
# types, friendly-name resolution).
add_executable(simple_rules_dsl_structure_test
    test_dsl_structure.cpp
    stubs/host_stubs.cpp
    ${COMPONENTS_DIR}/simple_rules/simple_rules.cpp
    ${COMPONENTS_DIR}/simple_rules/dsl_parser.cpp
    ${COMPONENTS_DIR}/simple_rules/expr_eval.cpp
    ${COMPONENTS_DIR}/device_cmd/device_cmd.cpp
    ${COMPONENTS_DIR}/event_bus/event_bus.cpp
)

target_include_directories(simple_rules_dsl_structure_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/simple_rules/include
    ${COMPONENTS_DIR}/event_bus/include
    ${COMPONENTS_DIR}/rule_store/include
    ${COMPONENTS_DIR}/zap_common/include
    ${COMPONENTS_DIR}/zigbee_mgr/include
    ${COMPONENTS_DIR}/device_shadow/include
    ${COMPONENTS_DIR}/zhc_adapter/include
    ${COMPONENTS_DIR}/device_cmd/include
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/cron_parser/include
)

target_compile_options(simple_rules_dsl_structure_test PRIVATE -Wall -Wextra -Werror)

# Edge-triggered device rules (heartbeat, change, seeding) + status / Run now.
add_executable(simple_rules_edge_status_test
    test_edge_status.cpp
    stubs/host_stubs.cpp
    ${COMPONENTS_DIR}/simple_rules/simple_rules.cpp
    ${COMPONENTS_DIR}/simple_rules/dsl_parser.cpp
    ${COMPONENTS_DIR}/simple_rules/expr_eval.cpp
    ${COMPONENTS_DIR}/device_cmd/device_cmd.cpp
    ${COMPONENTS_DIR}/event_bus/event_bus.cpp
)

target_include_directories(simple_rules_edge_status_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/simple_rules/include
    ${COMPONENTS_DIR}/event_bus/include
    ${COMPONENTS_DIR}/rule_store/include
    ${COMPONENTS_DIR}/zap_common/include
    ${COMPONENTS_DIR}/zigbee_mgr/include
    ${COMPONENTS_DIR}/device_shadow/include
    ${COMPONENTS_DIR}/zhc_adapter/include
    ${COMPONENTS_DIR}/device_cmd/include
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/cron_parser/include
)

target_compile_options(simple_rules_edge_status_test PRIVATE -Wall -Wextra -Werror)

# Tier-2 value-expression evaluator — pure TU, no stubs. ASan+UBSan because
# expr_compile parses REST/cloud-supplied text on the P4 (fuzz loop inside).
add_executable(simple_rules_expr_test
    test_expr_eval.cpp
    ${COMPONENTS_DIR}/simple_rules/expr_eval.cpp
)
target_include_directories(simple_rules_expr_test PRIVATE
    ${COMPONENTS_DIR}/simple_rules/include
)
target_compile_options(simple_rules_expr_test PRIVATE
    -Wall -Wextra -Werror -fsanitize=address,undefined)
target_link_options(simple_rules_expr_test PRIVATE
    -fsanitize=address,undefined)

# simple_rules_init reports a subscription or task that did not start (review 2026-12-16 R13).
add_executable(simple_rules_init_test
    test_init.cpp
    stubs/host_stubs.cpp
    ${COMPONENTS_DIR}/simple_rules/simple_rules.cpp
    ${COMPONENTS_DIR}/simple_rules/dsl_parser.cpp
    ${COMPONENTS_DIR}/simple_rules/expr_eval.cpp
    ${COMPONENTS_DIR}/device_cmd/device_cmd.cpp
    ${COMPONENTS_DIR}/event_bus/event_bus.cpp
)

target_include_directories(simple_rules_init_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/simple_rules/include
    ${COMPONENTS_DIR}/event_bus/include
    ${COMPONENTS_DIR}/rule_store/include
    ${COMPONENTS_DIR}/zap_common/include
    ${COMPONENTS_DIR}/zigbee_mgr/include
    ${COMPONENTS_DIR}/device_shadow/include
    ${COMPONENTS_DIR}/zhc_adapter/include
    ${COMPONENTS_DIR}/device_cmd/include
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/cron_parser/include
)

target_compile_options(simple_rules_init_test PRIVATE -Wall -Wextra -Werror)

# rule.check: a parse without a save (remote rules editing, spec 2026-10-05 §3.3).
add_executable(simple_rules_check_test
    test_check.cpp
    stubs/host_stubs.cpp
    ${COMPONENTS_DIR}/simple_rules/simple_rules.cpp
    ${COMPONENTS_DIR}/simple_rules/dsl_parser.cpp
    ${COMPONENTS_DIR}/simple_rules/expr_eval.cpp
    ${COMPONENTS_DIR}/device_cmd/device_cmd.cpp
    ${COMPONENTS_DIR}/event_bus/event_bus.cpp
    ${COMPONENTS_DIR}/cron_parser/cron_parser.cpp
)

target_include_directories(simple_rules_check_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/simple_rules/include
    ${COMPONENTS_DIR}/event_bus/include
    ${COMPONENTS_DIR}/rule_store/include
    ${COMPONENTS_DIR}/zap_common/include
    ${COMPONENTS_DIR}/zigbee_mgr/include
    ${COMPONENTS_DIR}/device_shadow/include
    ${COMPONENTS_DIR}/zhc_adapter/include
    ${COMPONENTS_DIR}/device_cmd/include
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/cron_parser/include
)

target_compile_options(simple_rules_check_test PRIVATE -Wall -Wextra -Werror)

# Time#Cron rules against a simulated clock, with the real cron_parser.
add_executable(simple_rules_cron_test
    test_cron.cpp
    stubs/host_stubs.cpp
    ${COMPONENTS_DIR}/simple_rules/simple_rules.cpp
    ${COMPONENTS_DIR}/simple_rules/dsl_parser.cpp
    ${COMPONENTS_DIR}/simple_rules/expr_eval.cpp
    ${COMPONENTS_DIR}/device_cmd/device_cmd.cpp
    ${COMPONENTS_DIR}/event_bus/event_bus.cpp
    ${COMPONENTS_DIR}/cron_parser/cron_parser.cpp
)

target_include_directories(simple_rules_cron_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/simple_rules/include
    ${COMPONENTS_DIR}/event_bus/include
    ${COMPONENTS_DIR}/rule_store/include
    ${COMPONENTS_DIR}/zap_common/include
    ${COMPONENTS_DIR}/zigbee_mgr/include
    ${COMPONENTS_DIR}/device_shadow/include
    ${COMPONENTS_DIR}/zhc_adapter/include
    ${COMPONENTS_DIR}/device_cmd/include
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/cron_parser/include
)

target_compile_options(simple_rules_cron_test PRIVATE -Wall -Wextra -Werror)

# A save flash refuses: told to the caller, a new rule taken back, a change kept until a restart.
add_executable(simple_rules_save_refused_test
    test_save_refused.cpp
    stubs/host_stubs.cpp
    ${COMPONENTS_DIR}/simple_rules/simple_rules.cpp
    ${COMPONENTS_DIR}/simple_rules/dsl_parser.cpp
    ${COMPONENTS_DIR}/simple_rules/expr_eval.cpp
    ${COMPONENTS_DIR}/device_cmd/device_cmd.cpp
    ${COMPONENTS_DIR}/event_bus/event_bus.cpp
)

target_include_directories(simple_rules_save_refused_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/simple_rules/include
    ${COMPONENTS_DIR}/event_bus/include
    ${COMPONENTS_DIR}/rule_store/include
    ${COMPONENTS_DIR}/zap_common/include
    ${COMPONENTS_DIR}/zigbee_mgr/include
    ${COMPONENTS_DIR}/device_shadow/include
    ${COMPONENTS_DIR}/zhc_adapter/include
    ${COMPONENTS_DIR}/device_cmd/include
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/cron_parser/include
)

target_compile_options(simple_rules_save_refused_test PRIVATE -Wall -Wextra -Werror)

enable_testing()
# gpio.set / gpio.toggle / pwm.set: grammar, the pin check hook, the run hook.
add_executable(simple_rules_gpio_actions_test
    test_gpio_actions.cpp
    stubs/host_stubs.cpp
    ${COMPONENTS_DIR}/simple_rules/simple_rules.cpp
    ${COMPONENTS_DIR}/simple_rules/dsl_parser.cpp
    ${COMPONENTS_DIR}/simple_rules/expr_eval.cpp
    ${COMPONENTS_DIR}/device_cmd/device_cmd.cpp
    ${COMPONENTS_DIR}/event_bus/event_bus.cpp
)

target_include_directories(simple_rules_gpio_actions_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/simple_rules/include
    ${COMPONENTS_DIR}/event_bus/include
    ${COMPONENTS_DIR}/rule_store/include
    ${COMPONENTS_DIR}/zap_common/include
    ${COMPONENTS_DIR}/zigbee_mgr/include
    ${COMPONENTS_DIR}/device_shadow/include
    ${COMPONENTS_DIR}/zhc_adapter/include
    ${COMPONENTS_DIR}/device_cmd/include
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/cron_parser/include
)

target_compile_options(simple_rules_gpio_actions_test PRIVATE -Wall -Wextra -Werror)

# strip.set / strip.off / sound.play / sound.stop: grammar, the check hooks, the run hooks.
add_executable(simple_rules_sound_strip_actions_test
    test_sound_strip_actions.cpp
    stubs/host_stubs.cpp
    ${COMPONENTS_DIR}/simple_rules/simple_rules.cpp
    ${COMPONENTS_DIR}/simple_rules/dsl_parser.cpp
    ${COMPONENTS_DIR}/simple_rules/expr_eval.cpp
    ${COMPONENTS_DIR}/device_cmd/device_cmd.cpp
    ${COMPONENTS_DIR}/event_bus/event_bus.cpp
)

target_include_directories(simple_rules_sound_strip_actions_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/simple_rules/include
    ${COMPONENTS_DIR}/event_bus/include
    ${COMPONENTS_DIR}/rule_store/include
    ${COMPONENTS_DIR}/zap_common/include
    ${COMPONENTS_DIR}/zigbee_mgr/include
    ${COMPONENTS_DIR}/device_shadow/include
    ${COMPONENTS_DIR}/zhc_adapter/include
    ${COMPONENTS_DIR}/device_cmd/include
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/cron_parser/include
)

target_compile_options(simple_rules_sound_strip_actions_test PRIVATE -Wall -Wextra -Werror)

# Rule texts at the edges of the language, shared with the programs that write rules for the hub.
add_executable(simple_rules_rule_lines_test
    test_rule_lines.cpp
    stubs/host_stubs.cpp
    ${COMPONENTS_DIR}/simple_rules/simple_rules.cpp
    ${COMPONENTS_DIR}/simple_rules/dsl_parser.cpp
    ${COMPONENTS_DIR}/simple_rules/expr_eval.cpp
    ${COMPONENTS_DIR}/device_cmd/device_cmd.cpp
    ${COMPONENTS_DIR}/event_bus/event_bus.cpp
)

target_include_directories(simple_rules_rule_lines_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/stubs
    ${COMPONENTS_DIR}/simple_rules/include
    ${COMPONENTS_DIR}/event_bus/include
    ${COMPONENTS_DIR}/rule_store/include
    ${COMPONENTS_DIR}/zap_common/include
    ${COMPONENTS_DIR}/zigbee_mgr/include
    ${COMPONENTS_DIR}/device_shadow/include
    ${COMPONENTS_DIR}/zhc_adapter/include
    ${COMPONENTS_DIR}/device_cmd/include
    ${COMPONENTS_DIR}/mqtt_gw/include
    ${COMPONENTS_DIR}/cron_parser/include
)

target_compile_options(simple_rules_rule_lines_test PRIVATE -Wall -Wextra -Werror)

add_test(NAME simple_rules_expr COMMAND simple_rules_expr_test)
add_test(NAME simple_rules_event_loop  COMMAND simple_rules_event_loop_test)
add_test(NAME simple_rules_integrity   COMMAND simple_rules_integrity_test)
add_test(NAME simple_rules_bool_match  COMMAND simple_rules_bool_match_test)
add_test(NAME simple_rules_action_shadow COMMAND simple_rules_action_shadow_test)
add_test(NAME simple_rules_update_persist COMMAND simple_rules_update_persist_test)
add_test(NAME simple_rules_condition_matrix COMMAND simple_rules_condition_matrix_test)
add_test(NAME simple_rules_action_matrix COMMAND simple_rules_action_matrix_test)
add_test(NAME simple_rules_dsl_structure COMMAND simple_rules_dsl_structure_test)
add_test(NAME simple_rules_edge_status COMMAND simple_rules_edge_status_test)
add_test(NAME simple_rules_check COMMAND simple_rules_check_test)
add_test(NAME simple_rules_cron COMMAND simple_rules_cron_test)
add_test(NAME simple_rules_init COMMAND simple_rules_init_test)
add_test(NAME simple_rules_save_refused COMMAND simple_rules_save_refused_test)
add_test(NAME simple_rules_gpio_actions COMMAND simple_rules_gpio_actions_test)
add_test(NAME simple_rules_sound_strip_actions COMMAND simple_rules_sound_strip_actions_test)
add_test(NAME simple_rules_rule_lines COMMAND simple_rules_rule_lines_test ${CMAKE_CURRENT_SOURCE_DIR}/hub-rule-lines.txt)
