// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: Apache-2.0
//
// task_stacks.h — single source of truth for FreeRTOS task stack sizes.
// Edit values here only.
#pragma once
#include <cstdint>

namespace zhac::stack {

// 10 KB (8 KB before W6-T2 fix round 1, review I3): a rule's set runs here -- the rule (~2.7 KB with the bus drain),
// device_cmd_set_many 544 B, an `on_for` pre-hook re-entering it (+~1 KB), the adapter's message (~1.25 KB), the
// converter and send_encoded's log line (~1.3 KB): ~6.7 KB measured with -fstack-usage, < 1.5 KB left of 8 KB.
// +2 KB internal RAM on the P4 (PSRAM where zhac_task_create can put stacks, S31).
inline constexpr uint32_t kEventBus     = 10240;
inline constexpr uint32_t kLog          = 6144;
inline constexpr uint32_t kRuleFlush    = 6144;   // NVS commit + ESP_LOGI
inline constexpr uint32_t kZapFlush     = 6144;   // ditto — observed free=136B at 3072
inline constexpr uint32_t kZbIdentity   = 4096;
inline constexpr uint32_t kZbConfigure  = 6144;
inline constexpr uint32_t kZbInterview  = 8192;
// rule_cron: the per-second cron tick path can chain into
// execute_rule → on_script_run → lua_scheduler_push_run_named, which
// stack-allocates a full LuaMsg (~256 B union of payload/named).
// 4 KB was tight even at minute resolution; per-second tripped the
// stack-protection canary. 8 KB gave ~2× margin then.
// 10 KB since round 2026-12-07 C11 fix round 1 (W6-T2 ruling): a cron rule's set now runs the same chain as
// TaskEventBus (rule ~1.7 KB, device_cmd_set_many, an `on_for` pre-hook, the adapter's message, the converter and
// send_encoded's log line): ~6.6 KB by -fstack-usage, ~1.4 KB left of 8 KB. +2 KB internal RAM on the P4 (PSRAM
// where zhac_task_create can put stacks, S31).
inline constexpr uint32_t kRuleCron     = 10240;
inline constexpr uint32_t kDeviceShadow = 4096;
// zhac-wired-core's TaskZigbee (esp-zigbee-lib mainloop): every frame is decoded
// inside the stack's APS callback, and decode -> shadow -> event bus -> log came
// within a few hundred bytes of the 8 KB it had (review 2026-10-24 ZR-04). In
// PSRAM where zhac_task_create can put stacks (S31), internal RAM on the P4.
inline constexpr uint32_t kEspZigbee    = 16384;
inline constexpr uint32_t kMqttPub      = 6144;
inline constexpr uint32_t kTgWorker     = 16384;  // TLS handshake to api.telegram.org
                                                  // needs ~10 KB for mbedtls SHA + x509.

}  // namespace zhac::stack
