// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// Bridge between zhc_adapter (which owns ZCL frame encoding) and the
// ZNP radio. The adapter calls our `zhc_send_af` with a fully-formed
// ZCL frame (header + payload) plus destination addressing; we patch
// the TSN into the ZCL header and wrap in AF_DATA_REQUEST.
//
// Registered at startup by `zigbee_mgr_init` via
// `zhac_adapter_register_send`.

#include "zhc_adapter.h"
#include "zigbee_mgr.h"
#include "znp_driver.h"
#include "zcl_seq.h"   // zcl_seq_next()
#include "zigbee_pool.h" // zigbee_pool_snapshot: power source for the sleepy check

#include "esp_log.h"
#include <cstdint>
#include <cstring>

static const char* TAG = "zhc_send";

// Returns the TSN put on the air (zcl_seq_next(): 1..255), or 0 when nothing was sent. The adapter matches a
// device's Write Attributes Response against it (zhac_af_send_fn_t).
extern "C" uint8_t zhc_send_af(uint16_t nwk_addr, uint8_t dst_ep,
                                uint16_t cluster_id,
                                const uint8_t* zcl_data, size_t zcl_len, uint16_t profile_id, uint8_t src_ep) {
    if (!zcl_data || zcl_len < 3 || zcl_len > 200) return 0;
    // The ZNP path sends from endpoint 1 only (the dual-chip boards, no longer built): another source endpoint
    // (Schneider EER53000: 11) is refused, said plainly (W6-H4).
    if (src_ep > 1) {
        ESP_LOGW(TAG, "cluster 0x%04x: source endpoint %u not sent (the ZNP path sends from endpoint 1)", cluster_id,
                 src_ep);
        return 0;
    }
    // ZNP's AF_DATA_REQUEST takes the profile of the registered source endpoint: one with another APS profile
    // (Shelly Gen4 RPC 0xC001) cannot be sent on this radio path; refused, said plainly.
    if (profile_id != 0 && profile_id != 0x0104) {
        ESP_LOGW(TAG, "cluster 0x%04x: APS profile 0x%04x not sent (the ZNP path has Home Automation only)",
                 cluster_id, profile_id);
        return 0;
    }

    // Patch TSN into the ZCL header (byte 1). Encoder writes 0x00 as a
    // placeholder; we own the global sequence so responses correlate
    // with requests on the same side as `zigbee_zcl_on_off` does.
    uint8_t zcl_local[200];
    std::memcpy(zcl_local, zcl_data, zcl_len);
    const uint8_t seq = zcl_seq_next();
    // Header shape depends on manufacturer-specific bit (fc & 0x04).
    // Standard frames: [fc][tsn][cmd] — tsn at byte 1.
    // Manu-specific:   [fc][mc:2][tsn][cmd] — tsn at byte 3.
    const bool manu_specific = (zcl_local[0] & 0x04) != 0;
    if (manu_specific && zcl_len < 5) return 0;
    zcl_local[manu_specific ? 3 : 1] = seq;

    // §4 (FINDINGS.md): this used to hand-assemble the AF_DATA_REQUEST and
    // blind-retry the SREQ 3× — the generic adapter→radio path is the one
    // every library-matched device command (On/Off Toggle, cover step, …)
    // flows through, so a re-sent frame after a lost SRSP double-fired the
    // command on-air. Route through the shared builder as NON-IDEMPOTENT:
    // single send, gated on AF_DATA_CONFIRM (no blind retry). The builder
    // owns the AF header so there is one definition of the wire frame.
    if (!zigbee_af_send_zcl(nwk_addr, dst_ep, cluster_id, seq,
                            zcl_local, static_cast<uint32_t>(zcl_len),
                            /*idempotent=*/false, /*confirm=*/2000)) {
        ESP_LOGE(TAG, "AF_DATA_REQUEST failed nwk=0x%04x cl=0x%04x",
                 nwk_addr, cluster_id);
        return 0;
    }
    ESP_LOGI(TAG, "zhc send nwk=0x%04x ep=%u cl=0x%04x len=%u seq=%u",
             nwk_addr, dst_ep, cluster_id,
             static_cast<unsigned>(zcl_len), seq);
    return seq;
}

// Does this device switch its radio off between polls? ZNP gives us no
// neighbour table here, so a battery power source (ZCL powerSource 0x03,
// bit 7 = backup battery) marks it. The adapter then holds writes and Tuya
// queries for it and resends them when it next transmits.
static bool zhc_is_sleepy(uint64_t ieee) {
    ZapDevice d{};
    return zigbee_pool_snapshot(ieee, &d) && (d.power_source & 0x7F) == 0x03;
}

extern "C" void zhc_send_bridge_register(void) {
    zhac_adapter_register_send(&zhc_send_af);
    zhac_adapter_register_sleepy(&zhc_is_sleepy);
}
