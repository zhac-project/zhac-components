// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
// components/zigbee_mgr/zigbee_diagnostics.cpp
//
// 32-slot unhandled-frame ring. When the ZCL dispatch pipeline produces
// zero attrs for a frame (all decoders miss), we record (cluster, attr
// or cmd, is_cmd, ieee, ts, count). Entries are keyed by the
// triple (cluster, attr_or_cmd, is_cmd) so repeat hits bump a
// counter rather than flooding the ring.
//
// Not CRITICAL but feeds a future Diagnostics UI tab + drives
// prioritization for pipeline converter-body extraction work.
//
// R4: a log per device sits next to the ring (same lock): ZAP_MAX_DEVICES
// blocks in PSRAM, found by IEEE, so a reused pool slot never shows another
// device's frames; zb_diag_forget drops one when the device is removed.

#include "zigbee_diagnostics.h"
#include "zap_common.h"
#include "zcl_attribute.h"
#include "zhc/zcl/header.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <cstring>
#include <cstdlib>

static const char* TAG = "zb_diag";

namespace {

constexpr size_t SLOTS = 32;

struct Slot : ZbUnhandledFrame {
    bool in_use;
};

// One device's log: found by IEEE (0 = a free block), entries in first-seen order.
struct DevBlock {
    uint64_t       ieee;
    uint8_t        n;
    ZbDevUnhandled e[ZB_DIAG_DEVICE_MAX];
};

Slot*             s_ring = nullptr;
DevBlock*         s_dev  = nullptr;   // ZAP_MAX_DEVICES blocks, PSRAM; null = the device log is off (the ring still works)
SemaphoreHandle_t s_mtx  = nullptr;   // guards the ring and the device log

uint32_t now_s() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000000ULL);
}

int find_slot_locked(uint16_t cluster, uint16_t ac, bool is_cmd) {
    for (size_t i = 0; i < SLOTS; i++) {
        if (!s_ring[i].in_use) continue;
        if (s_ring[i].cluster_id == cluster &&
            s_ring[i].attr_or_cmd_id == ac &&
            static_cast<bool>(s_ring[i].is_cmd) == is_cmd)
            return static_cast<int>(i);
    }
    return -1;
}

int find_free_or_lru_locked() {
    int free_idx = -1;
    int lru_idx = 0;
    uint32_t lru_ts = 0xFFFFFFFFu;
    for (size_t i = 0; i < SLOTS; i++) {
        if (!s_ring[i].in_use) {
            if (free_idx < 0) free_idx = static_cast<int>(i);
        } else if (s_ring[i].last_seen_s < lru_ts) {
            lru_ts = s_ring[i].last_seen_s;
            lru_idx = static_cast<int>(i);
        }
    }
    return free_idx >= 0 ? free_idx : lru_idx;
}

bool same_frame(const ZbFrameId& a, const ZbFrameId& b) {
    return a.id == b.id && a.mfr == b.mfr && a.is_cmd == b.is_cmd && a.has_id == b.has_id &&
           a.has_mfr == b.has_mfr && a.cluster_specific == b.cluster_specific;
}

// ZCL plumbing, not a gap, for the device log: it keeps what the device itself sends, a global Report Attributes (0x0A)
// and cluster-specific commands. Every other global command is plumbing (Read Attributes Response, Default /
// Configure Reporting / Write responses, Discover ...: replies to something the hub asked), and so is any frame on a
// cluster every device serves for housekeeping (the interview's Basic reads, OTA queries, Poll Control check-ins). On
// the Tuya cluster the MCU housekeeping commands 0x11 / 0x24 / 0x25 are plumbing too: the hub answers them itself.
// A frame shorter than its header has no command id and may be a real report, so it is kept.
// ponytail: a remote's Scenes / Groups commands are not logged per device (input housekeeping); the static
// `output_clusters` gap names them for a generic device. Tuya 0x11 / 0x24 / 0x25 are hardcoded; a table if more
// clusters get their own housekeeping.
bool is_plumbing(uint16_t cluster_id, const uint8_t* zcl, size_t len) {
    if (zcl_cluster_is_housekeeping_in(cluster_id)) return true;
    zhc::ZclHeader h{};
    size_t hl = 0;
    if (!zhc::parse_zcl_header({zcl, zcl ? len : 0}, h, hl)) return false;
    if (!h.cluster_specific) return h.command_id != 0x0A;
    return cluster_id == 0xEF00 && (h.command_id == 0x11 || h.command_id == 0x24 || h.command_id == 0x25);
}

DevBlock* find_block_locked(uint64_t ieee) {
    for (uint16_t i = 0; i < ZAP_MAX_DEVICES; i++)
        if (s_dev[i].ieee == ieee) return &s_dev[i];
    return nullptr;
}

void log_device_locked(uint64_t ieee, uint16_t cluster_id, const ZbFrameId& f) {
    DevBlock* b = find_block_locked(ieee);
    if (!b) {
        b = find_block_locked(0);
        // ponytail: with no free block (more IEEEs since boot than the pool holds, which removal rules out), a frame is not logged.
        if (!b) return;
        b->ieee = ieee;
        b->n    = 0;
    }
    for (uint8_t i = 0; i < b->n; i++) {
        if (b->e[i].cluster_id == cluster_id && same_frame(b->e[i].f, f)) {
            if (b->e[i].count < 0xFFFF) b->e[i].count++;
            return;
        }
    }
    // ponytail: a device keeps its first 8 distinct frames; per-entry age and LRU if reports show that matters.
    if (b->n < ZB_DIAG_DEVICE_MAX) b->e[b->n++] = ZbDevUnhandled{cluster_id, 1, f};
}

}  // namespace

ZbFrameId zb_diag_frame_id(const uint8_t* zcl, size_t len) {
    ZbFrameId r{};
    r.is_cmd = true;
    if (!zcl) len = 0;
    zhc::ZclHeader h{};
    size_t hl = 0;
    if (!zhc::parse_zcl_header({zcl, len}, h, hl)) return r;   // shorter than its header: no id, no manufacturer code
    r.cluster_specific = h.cluster_specific;
    r.has_mfr          = h.manufacturer_specific;
    r.mfr              = h.manufacturer_code;
    if (!h.cluster_specific && (h.command_id == 0x0A || h.command_id == 0x01)) {   // Report Attributes / Read Attributes Response
        r.is_cmd = false;
        if (len >= hl + 2) {
            r.id     = static_cast<uint16_t>(zcl[hl] | (zcl[hl + 1] << 8));
            r.has_id = true;
        }
    } else {
        r.id     = h.command_id;
        r.has_id = true;
    }
    return r;
}

void zb_diag_init() {
    if (s_ring) return;
    if (!s_mtx) s_mtx = xSemaphoreCreateMutex();
    configASSERT(s_mtx);
    s_ring = static_cast<Slot*>(
        heap_caps_calloc(SLOTS, sizeof(Slot),
                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_ring) {
        ESP_LOGE(TAG, "PSRAM alloc failed — diagnostics disabled");
        return;
    }
    s_dev = static_cast<DevBlock*>(
        heap_caps_calloc(ZAP_MAX_DEVICES, sizeof(DevBlock),
                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!s_dev) ESP_LOGE(TAG, "PSRAM alloc failed — the per-device log is off");
    ESP_LOGI(TAG, "unhandled-frame ring ready (%u slots, %u device blocks)", (unsigned)SLOTS, s_dev ? (unsigned)ZAP_MAX_DEVICES : 0u);
}

void zb_diag_record_unhandled(uint16_t cluster_id, const uint8_t* zcl, size_t len, uint64_t ieee) {
    if (!s_ring || !s_mtx) return;
    const ZbFrameId f = zb_diag_frame_id(zcl, len);
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    int idx = find_slot_locked(cluster_id, f.id, f.is_cmd);
    if (idx < 0) {
        idx = find_free_or_lru_locked();
        s_ring[idx].in_use           = true;
        s_ring[idx].cluster_id       = cluster_id;
        s_ring[idx].attr_or_cmd_id   = f.id;
        s_ring[idx].is_cmd           = f.is_cmd ? 1 : 0;
        s_ring[idx].count            = 0;
    }
    s_ring[idx].count++;
    s_ring[idx].last_seen_s = now_s();
    s_ring[idx].last_ieee   = ieee;
    if (ieee && s_dev && !is_plumbing(cluster_id, zcl, len)) log_device_locked(ieee, cluster_id, f);
    xSemaphoreGive(s_mtx);
}

static int cmp_desc(const void* a, const void* b) {
    const auto* ea = static_cast<const ZbUnhandledFrame*>(a);
    const auto* eb = static_cast<const ZbUnhandledFrame*>(b);
    if (eb->last_seen_s > ea->last_seen_s) return 1;
    if (eb->last_seen_s < ea->last_seen_s) return -1;
    return 0;
}

uint16_t zb_diag_snapshot(ZbUnhandledFrame* out, uint16_t max) {
    if (!s_ring || !s_mtx || !out || max == 0) return 0;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    uint16_t n = 0;
    for (size_t i = 0; i < SLOTS && n < max; i++) {
        if (s_ring[i].in_use) {
            out[n++] = s_ring[i];
        }
    }
    xSemaphoreGive(s_mtx);
    if (n > 1) qsort(out, n, sizeof(ZbUnhandledFrame), cmp_desc);
    return n;
}

uint16_t zb_diag_device_snapshot(uint64_t ieee, ZbDevUnhandled* out, uint16_t max) {
    if (!s_dev || !s_mtx || !ieee || !out || max == 0) return 0;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    uint16_t n = 0;
    if (const DevBlock* b = find_block_locked(ieee)) {
        for (; n < b->n && n < max; n++) out[n] = b->e[n];
    }
    xSemaphoreGive(s_mtx);
    return n;
}

void zb_diag_forget(uint64_t ieee) {
    if (!s_dev || !s_mtx || !ieee) return;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    if (DevBlock* b = find_block_locked(ieee)) memset(b, 0, sizeof(*b));
    xSemaphoreGive(s_mtx);
}

void zb_diag_reset() {
    if (!s_ring || !s_mtx) return;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    memset(s_ring, 0, SLOTS * sizeof(Slot));
    if (s_dev) memset(s_dev, 0, ZAP_MAX_DEVICES * sizeof(DevBlock));
    xSemaphoreGive(s_mtx);
}
