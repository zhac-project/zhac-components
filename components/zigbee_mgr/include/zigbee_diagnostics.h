// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <cstdint>
#include <cstddef>

// P3 observability: track frames the ZCL pipeline can't handle.
//
// Triggered when an AF_INCOMING_MSG passes all dispatch stages
// (FromRule → CommandRule → VendorRule → runtime translator) with no
// attribute emission. Often harmless (ZCL default responses, config
// reads the UI requested) but sometimes a genuine gap — a vendor
// converter we haven't extracted yet.
//
// Bounded PSRAM ring (32 slots, LRU-eviction on overflow). Exposed
// via /api/diagnostics/unhandled so an operator can decide whether to
// teach the pipeline a new pattern.
//
// R4: the same frames also go to a small log per device (8 kinds each,
// keyed by IEEE, RAM only), which the device's support status reads.

// What an unhandled frame is filed under (R4 D5).
struct ZbFrameId {
    uint16_t id;                // has_id: for a global 0x0A / 0x01, the first attribute id; for any other frame, the command id
    uint16_t mfr;               // has_mfr: the manufacturer code from the header
    bool     is_cmd;            // kind "cmd"; false means "attr" (a global 0x0A / 0x01)
    bool     has_id;            // false: the frame ends before its id
    bool     has_mfr;
    bool     cluster_specific;
};
// The one parse of a raw ZCL frame (header + first id). Never reads zcl[len] or beyond; a null frame counts as length 0.
// A frame shorter than its header has neither id nor manufacturer code, and is_cmd.
ZbFrameId zb_diag_frame_id(const uint8_t* zcl, size_t len);

struct ZbUnhandledFrame {
    uint16_t cluster_id;
    uint16_t attr_or_cmd_id;   // is_cmd == 0: the first attribute id of a global report / read response; else the command id (0 when the frame has none)
    uint8_t  is_cmd;           // 0 = attr, 1 = cmd; the ring's key is (cluster_id, attr_or_cmd_id, is_cmd)
    uint8_t  _pad;
    uint32_t count;            // occurrences since last reset
    uint32_t last_seen_s;      // Unix epoch of the most recent hit
    uint64_t last_ieee;        // IEEE of the most recent reporting device
};

void zb_diag_init();

// A frame no converter took. It always goes to the global ring (with id 0 when the frame has none). It also goes to the
// device's own log when ieee != 0, unless it is ZCL plumbing. The log keeps what the device itself sends: a global
// Report Attributes (0x0A) and cluster-specific commands. Left out: every other global command (Read Attributes
// Response, Default / Configure Reporting / Write responses ... answer something the hub asked), any frame on an
// input-housekeeping cluster, and the Tuya MCU housekeeping commands 0x11 / 0x24 / 0x25 on cluster 0xEF00 (the hub
// handles them). A frame shorter than its header is kept (no id).
void zb_diag_record_unhandled(uint16_t cluster_id, const uint8_t* zcl, size_t len, uint64_t ieee);

// Snapshot the current ring (caller-provided buffer). Returns count copied.
// Entries are ordered by most recent `last_seen_s` first.
uint16_t zb_diag_snapshot(ZbUnhandledFrame* out, uint16_t max);

// One entry of a device's own log.
struct ZbDevUnhandled { uint16_t cluster_id; uint16_t count; ZbFrameId f; };   // count saturates at 65535
static constexpr uint16_t ZB_DIAG_DEVICE_MAX = 8;
// The device's log, first seen first; 0 = none (or no such device).
uint16_t zb_diag_device_snapshot(uint64_t ieee, ZbDevUnhandled* out, uint16_t max);
// The device was removed: drop its log.
void zb_diag_forget(uint64_t ieee);

// Clears the ring and every device log.
void zb_diag_reset();
