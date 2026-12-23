// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// components/zigbee_mgr/include/zigbee_mgr.h
//
// The radio operations the rest of the hub calls. The firmware's radio backend implements them
// (zhac-wired-core/components/esp_zigbee_backend); zigbee_pool_remove and zhc_shadow_resume_timers are this component's.
#pragma once
#include "zap_common.h"
#include <cstdint>

// Open/close permit join window (0 = close, 255 = open indefinitely).
bool zigbee_permit_join(uint8_t duration_s);

// Add / remove a device endpoint's ZCL Groups (0x0004) membership. A member of
// group N obeys commands (incl. hardware zone-remote groupcasts) sent to N.
// Delivery-confirmed only; authoritative state via Get Group Membership.
bool zigbee_zcl_group_add(uint16_t nwk_addr, uint8_t ep, uint16_t group_id);
bool zigbee_zcl_group_remove(uint16_t nwk_addr, uint8_t ep, uint16_t group_id);

// Read a device's actual ZCL group membership (Get Group Membership, cmd 0x02).
// Blocks up to 5 s for the device's response; fills out_gids (≤ max) + out_count.
// Returns true iff a response was received (out_count may be 0).
bool zigbee_zcl_get_group_membership(uint16_t nwk_addr, uint8_t ep,
                                     uint16_t* out_gids, uint8_t max, uint8_t* out_count);

// The coordinator's own IEEE address, 0 before the radio is up.
uint64_t zigbee_mgr_coordinator_ieee();

// ZDO bind/unbind between two devices on a specific cluster.
bool zigbee_zdo_bind(uint16_t src_nwk, uint64_t src_ieee, uint8_t src_ep,
                     uint16_t cluster, uint64_t dst_ieee, uint8_t dst_ep);
bool zigbee_zdo_unbind(uint16_t src_nwk, uint64_t src_ieee, uint8_t src_ep,
                       uint16_t cluster, uint64_t dst_ieee, uint8_t dst_ep);

// Send ZDO_MGMT_LEAVE_REQ to remove a device from the network.
bool zigbee_leave_req(uint16_t nwk_addr, uint64_t ieee);

// Re-run the full interview sequence for a device already in the pool, and
// forget its cached attribute rows (they come back as the device reports).
// Returns true if the request was accepted (device exists + queued); false
// on unknown device or full queue. Callers should propagate the bool.
bool zigbee_interview_trigger(uint64_t ieee);

// Remove a device from the in-memory pool by IEEE address.
// Returns true if found and removed.
bool zigbee_pool_remove(uint64_t ieee);

// Marks the network for a fresh start at the next boot (new network key, no
// devices). Call it before the restart. Returns true when the mark is written.
bool zigbee_force_recommission();

// Once at boot, when the pool, the shadow and the device options are restored and rules listen: gives every sensor
// its definition's "no motion" / vibration / running interval and starts the countdowns the restart cut off
// (device_shadow_resume_timers). zhc_shadow_bridge.cpp.
void zhc_shadow_resume_timers();
