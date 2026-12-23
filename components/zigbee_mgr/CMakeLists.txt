# SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# The protocol-neutral half of Zigbee: device pool, unhandled-frame log, identity parsing, configure queue, and the
# decode -> shadow bridge. No radio here: zigbee_mgr.h declares the radio operations, the firmware's backend
# (zhac-wired-core/components/esp_zigbee_backend) defines them.
idf_component_register(
    SRCS "zigbee_interview_utils.cpp" "zigbee_identity.cpp" "zigbee_configure_queue.cpp" "zcl_seq.cpp" "zhc_shadow_bridge.cpp" "zigbee_pool.cpp" "zigbee_diagnostics.cpp"
    INCLUDE_DIRS "include"
    REQUIRES freertos zap_common zap_store event_bus device_shadow esp_timer zhc_adapter
)
