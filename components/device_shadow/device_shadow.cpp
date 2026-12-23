// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "device_shadow.h"
#include "event_bus.h"
#include "zap_clock.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"   // EXT_RAM_BSS_ATTR — park the big CRC scratch in PSRAM
#include "esp_log.h"
#include "metrics/metrics_macros.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "zhac_task.h"
#include "freertos/timers.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "nvs_checked.h"
#include "zap_store.h"     // zap_store_data_part: the cache lives beside the device store
#include "esp_rom_crc.h"   // F26: esp_rom_crc32_le for blob integrity
#include <cstring>
#include <cstdio>
#include <ctime>
#include "task_stacks.h"

static const char* TAG = "device_shadow";
static const char* NVS_NS = "zap_shadow";
static constexpr uint32_t NVS_MIN_INTERVAL_S = 300; // max one NVS write per 5min per device
// A device whose cached keys are those on flash and only their values moved:
// at most one write per 30 min (review 2026-10-24 PB-02). A graceful restart or
// an OTA writes the rest first (device_shadow_flush_now).
static constexpr uint32_t NVS_VALUE_INTERVAL_S = 1800;
// A device whose saved record did not load for want of PSRAM (nvs_hold): how
// often task_shadow tries the load again. Its record is not written meanwhile.
static constexpr uint32_t NVS_HOLD_RETRY_S = 60;
// task_shadow cadence: the queue-drain timeout AND the housekeeping/
// persistence sweep period. Comments below cite this constant by name.
static constexpr uint32_t SWEEP_PERIOD_MS = 100;
// Depth of s_task_queue (timer-cb → task_shadow messages). Overflow is safe:
// both timer callbacks fall back to per-entry pending flags the sweep drains.
static constexpr UBaseType_t TASK_QUEUE_DEPTH = 16;

// Canonical internal attribute names.
static constexpr const char* KEY_OCCUPANCY = "occupancy";
static constexpr const char* KEY_VIBRATION = "vibration";
static constexpr const char* KEY_RUNNING   = "running";   // legacy Tuya covers (W6-H4)
static constexpr const char* KEY_NO_OCC_SINCE = "no_occupancy_since";
static constexpr const char* KEY_LAST_SEEN = "_last_seen";

// Cached NVS handle — opened once in init, kept open for firmware lifetime.
static nvs_handle_t s_nvs = 0;

// F26 (FINDINGS.md): the attr blob is stored as [ShadowBlobHdr][records] with a
// version byte + count + CRC32 over the records, so a torn / wrong-length /
// corrupt blob is rejected on load instead of being silently accepted as a
// truncated final attr.
//   v1 (until 2026-12-07): fixed 84-byte records, the ShadowAttr of then (key
//       28, value 48; ShadowAttrV1). Still read; a device's next change
//       rewrites it as v2.
//   v2 (z2m parity): variable records -- the key length (1..ATTR_KEY_MAX-1;
//       bit 7: SHADOW_ATTR_MAYBE_CUT), the key without its NUL, the type, then
//       the text length + the text (VAL_STR) or the int32 (little-endian, as on
//       both targets). A dozen-key device takes ~250 B of flash instead of ~1 KB.
// The blobs are read and written through buffers allocated to fit (PSRAM).
static constexpr uint8_t SHADOW_ATTR_BLOB_V1  = 1;
static constexpr uint8_t SHADOW_ATTR_BLOB_VER = 2;
// v3 = v2 with a 16-bit record count (`count` its low byte, `_pad` the rest): written only by a device of more than
// 255 keys (Danfoss Icon2, W6-T2), so a firmware before it still reads every other device's record.
static constexpr uint8_t SHADOW_ATTR_BLOB_V3  = 3;
struct __attribute__((packed)) ShadowBlobHdr {
    uint8_t  ver;     // SHADOW_ATTR_BLOB_V1 / SHADOW_ATTR_BLOB_VER
    uint8_t  count;   // number of records following (v3: its low byte)
    uint16_t _pad;    // v3: the count's high bits; else 0
    uint32_t crc;     // esp_rom_crc32_le(0, records, their length)
};
struct __attribute__((packed)) ShadowAttrV1 {
    char     key[28];
    uint8_t  val_type, flags;
    uint16_t _pad;
    union { int32_t int_val; char str_val[48]; };
    uint32_t ts;      // saved as 0
};
static_assert(sizeof(ShadowAttrV1) == 84);
// The old firmware cut every key to 27 characters (key[28]), so a v1 key of
// exactly 27 may be the cut copy of a longer one (`local_temperature_calibrati`).
// ShadowAttr::flags marks it until the device either reports that very key (a
// real one: Icon2 has occupied_heating_setpoint_1 beside _10.._15) or the whole
// key it was cut from, which retires it (drop_cut_key). Kept in v2 records.
static constexpr uint8_t SHADOW_ATTR_MAYBE_CUT = 0x01;
static constexpr size_t  SHADOW_V1_KEY_CUT     = sizeof(ShadowAttrV1::key) - 1;   // 27
static_assert(ATTR_KEY_MAX <= 128, "bit 7 of a v2 record's key-length byte is SHADOW_ATTR_MAYBE_CUT");
// The longest blob either version can hold: v2 with every slot at the longest key and text.
static constexpr size_t SHADOW_ATTR_BLOB_MAX =
    sizeof(ShadowBlobHdr) + DEVICE_SHADOW_ATTR_MAX * (size_t)(1 + (ATTR_KEY_MAX - 1) + 1 + 1 + (ATTR_STR_MAX - 1));
static_assert(SHADOW_ATTR_BLOB_MAX >= sizeof(ShadowBlobHdr) + 32 * sizeof(ShadowAttrV1));
// Attrs one report, staging window or debounce flush carries (the pipeline's
// scratch arrays below). A decoded report has at most 32 (ZHC_FIXED_PAYLOAD_CAP, W6-T1).
static constexpr uint8_t SHADOW_BATCH_MAX = 32;

// T27 (FINDINGS §9): the config blob ('c' key) was previously stored as the
// raw DeviceConfig bytes and loaded WITHOUT any integrity check or bounds
// clamp — a torn/short/corrupt NVS blob (or a hand-poked one) with
// filtered_count / debounce_ignore_count > DEVICE_CONFIG_FILTER_MAX made the
// pipeline filter / debounce loops walk past the 8-slot filtered[] /
// debounce_ignore[] arrays. Mirror the attr-blob defence: prepend a
// version+CRC header (CfgBlobHdr) so a corrupt config is rejected on load
// (entry falls back to defaults + re-populates from the SPA / live traffic),
// and clamp both counts on EVERY ingest path (load + set). NVS_SHADOW_VERSION
// is bumped 7→8 below so the headerless v7 'c' blobs are wiped, not rejected
// per-device. NOTE: the in-RAM cfg_crc / cfg_crc_valid fields are an unrelated
// write-dedupe (skip flash on an unchanged re-push); this CRC is the on-disk
// integrity guard.
// v1: the DeviceConfig of before 2026-12-07 (filter keys 28, 464 B;
// DeviceConfigV1), still read. v2: today's (filter keys ATTR_KEY_MAX).
static constexpr uint8_t SHADOW_CFG_BLOB_V1  = 1;
static constexpr uint8_t SHADOW_CFG_BLOB_VER = 2;
struct __attribute__((packed)) CfgBlobHdr {
    uint8_t  ver;     // SHADOW_CFG_BLOB_V1 / SHADOW_CFG_BLOB_VER
    uint8_t  _r0;
    uint16_t _pad;
    uint32_t crc;     // esp_rom_crc32_le(0, the config bytes, their length)
};
struct __attribute__((packed)) DeviceConfigV1 {
    uint32_t debounce_ms, throttle_ms;
    bool     last_seen_enabled, optimistic;
    uint8_t  filtered_count, debounce_ignore_count;
    char     filtered[DEVICE_CONFIG_FILTER_MAX][28];
    char     debounce_ignore[DEVICE_CONFIG_FILTER_MAX][28];
    uint16_t occupancy_timeout_s;
    uint8_t  occupancy_timeout_set, _cfg_pad;
};
static_assert(sizeof(DeviceConfigV1) == 464);
// The config blob scratches (PSRAM; ~800 B each would weigh on the callers'
// stacks): the save one is only used under FlashOrder (every config write holds
// it), the load one only by the single-task boot restore.
EXT_RAM_BSS_ATTR static uint8_t s_cfg_save_blob[sizeof(CfgBlobHdr) + sizeof(DeviceConfig)];
EXT_RAM_BSS_ATTR static uint8_t s_cfg_load_blob[sizeof(CfgBlobHdr) + sizeof(DeviceConfig)];

// Clamp the two variable-length-array counts to their backing array bound on
// any DeviceConfig that just crossed a trust boundary (NVS load, caller-
// supplied set_config). Defensive: a value > DEVICE_CONFIG_FILTER_MAX would
// over-read filtered[] / debounce_ignore[] in shadow_pipeline_filter and the
// debounce-bypass scan. Pure RAM work — safe anywhere, incl. under s_mutex.
static inline void cfg_clamp_counts(DeviceConfig* c) {
    if (c->filtered_count        > DEVICE_CONFIG_FILTER_MAX) c->filtered_count        = DEVICE_CONFIG_FILTER_MAX;
    if (c->debounce_ignore_count > DEVICE_CONFIG_FILTER_MAX) c->debounce_ignore_count = DEVICE_CONFIG_FILTER_MAX;
}

// Q76 (QWEN_FINDINGS triage): NVS keys cap at 15 chars, so the original
// "a%014llX" packed only 56 of the 64 IEEE bits — two devices differing only in
// the top MAC byte (e.g. different vendors) collided on a single shadow record.
// base36 packs the full 64-bit IEEE into ≤13 chars (+1 prefix ≤ 15). The v6→v7
// NVS bump (below) wipes the old 56-bit-keyed entries, so there's no migration.
static void shadow_key(char out[16], char prefix, uint64_t ieee) {
    out[0] = prefix;
    char tmp[16];
    int n = 0;
    do {
        unsigned d = (unsigned)(ieee % 36u);
        ieee /= 36u;
        tmp[n++] = (d < 10) ? (char)('0' + d) : (char)('a' + d - 10);
    } while (ieee);
    int w = 1;
    while (n > 0) out[w++] = tmp[--n];
    out[w] = '\0';
}

// ── Pipeline helpers (defined in shadow_pipeline.cpp) ────────────────────
extern "C" uint8_t shadow_pipeline_filter(const DeviceConfig*, const ZclAttribute*, uint8_t,
                                            ZclAttribute*, uint8_t);
extern "C" bool    shadow_pipeline_throttle_pass(DeviceConfig*, uint32_t*, uint32_t);
extern "C" int8_t  shadow_pipeline_debounce_bypass(const DeviceConfig*, const PendingState*,
                                                     const ZclAttribute*);
extern "C" void    shadow_pipeline_merge_pending(const DeviceConfig*, PendingState*,
                                                  const ZclAttribute*, uint8_t);
extern "C" uint8_t shadow_pipeline_flush_pending(PendingState*, ZclAttribute*, uint8_t);

// ── Shadow table (allocated in PSRAM on init) ─────────────────────────────
static DeviceShadowEntry* s_shadow = nullptr;
static uint16_t           s_count  = 0;

// Lock discipline (P1 lock/NVS decoupling — pre-fix refs :412/:446/:500/:334/
// :248):
//   s_mutex      — LEAF lock over the table. Nothing else is ever acquired
//                  inside it: no nvs_* (flash writes took tens-hundreds of ms
//                  on the radio RX path and across the 200-entry sweep), no
//                  event_bus_publish (bus snapshots under ITS lock and runs
//                  filters in the publisher's task — shadow→bus nesting let
//                  any filter touching the shadow API deadlock), no blocking
//                  xTimer ops (0-block-time posts are fine).
//   s_emit_mutex — serialises every ZCL_ATTR-emitting path and is ALWAYS
//                  taken BEFORE s_mutex. It owns the shared s_staged buffer
//                  and is held across publish_staged(), so events are
//                  published after s_mutex is released yet still in exactly
//                  the order their state mutations committed (parity with the
//                  old publish-under-s_mutex total order). Read-only API
//                  (get_attrs/get_config) takes s_mutex alone and is no
//                  longer stalled by publishes or flash writes.
// Bus subscribers/filters may call read-only shadow API; calling an emitting
// shadow API from a filter self-deadlocks on s_emit_mutex — same constraint
// the old code had on s_mutex, just on the outer lock now.
static SemaphoreHandle_t s_mutex;
static SemaphoreHandle_t s_emit_mutex;
// Flash order (review 2026-10-28, fix review M5): a sweep or a config setter
// copies an entry under s_mutex and writes it to flash after releasing it, so
// a remove (or clear_attrs) that erased the keys in between saw them written
// back -- a deleted device's cache and settings returned at the next boot, and
// a re-paired one inherited them. Every flash write of an entry holds this from
// before its copy to after its write, and every erase holds it too. Taken
// before s_emit_mutex and s_mutex, never inside them.
static SemaphoreHandle_t s_flash_mutex;
struct FlashOrder {
    FlashOrder()  { if (s_flash_mutex) xSemaphoreTakeRecursive(s_flash_mutex, portMAX_DELAY); }
    ~FlashOrder() { if (s_flash_mutex) xSemaphoreGiveRecursive(s_flash_mutex); }
    FlashOrder(const FlashOrder&) = delete;
    FlashOrder& operator=(const FlashOrder&) = delete;
};

// One housekeeping queue for both timer-callback kinds. Timer callbacks run
// on the SHARED FreeRTOS timer service task and must never block on s_mutex
// (a stalled shadow lock would freeze every software timer in the firmware) —
// they do a zero-timeout enqueue and task_shadow does the locked work.
enum class ShadowMsgKind : uint8_t { DebounceFlush, OccupancyTimeout, NoOccupancySince, ResetTimeout };
struct ShadowTaskMsg { uint64_t ieee; ShadowMsgKind kind; };
static QueueHandle_t s_task_queue;

static DeviceShadowEntry* find_entry(uint64_t ieee);   // fwd — used by persist helpers

// ── NVS helpers ───────────────────────────────────────────────────────────

// Keys a restore does not need, which change with every frame: _last_seen (the
// device store keeps last_seen) and linkquality. Saving them made every blob
// differ from the one on flash, so each device was rewritten every 5 min.
// Also the device timers' read keys on_at / off_at (and on_at_<gang> / off_at_<gang>):
// the deadline lives in the timer store, and a restart must not show a stale one.
static bool persisted_key(const char* key) {
    if (strncmp(key, KEY_LAST_SEEN, ATTR_KEY_MAX) == 0 || strncmp(key, "linkquality", ATTR_KEY_MAX) == 0) return false;
    return !zcl_attr_key_is_timer_read(key);
}

// Serialize [ShadowBlobHdr][v2 records] into `buf`, or with `buf` null only
// measure it. Pure RAM work — safe under s_mutex. F26: version + count + CRC
// header (see ShadowBlobHdr). Only what a restore needs (PB-02): the volatile
// keys above are left out and `ts` (seconds since that boot) is not saved, so
// the same values give the same bytes. Returns the total blob length.
static size_t attr_blob_serialize(uint8_t* buf, const ShadowAttr* attrs, uint16_t count) {
    size_t   len = sizeof(ShadowBlobHdr);
    uint16_t n   = 0;
    for (uint16_t i = 0; i < count; i++) {
        const ShadowAttr& a = attrs[i];
        if (!a.key[0] || !persisted_key(a.key)) continue;
        const bool    str = a.val_type == VAL_STR;
        if (str && a.str_val[0] == kZclLongMark) continue;   // a long text's marker: RAM only (device_shadow.h)
        const uint8_t kl  = (uint8_t)strnlen(a.key, ATTR_KEY_MAX - 1);
        const uint8_t sl  = str ? (uint8_t)strnlen(a.str_val, ATTR_STR_MAX - 1) : 0;
        if (buf) {
            uint8_t* p = buf + len;
            *p++ = kl | ((a.flags & SHADOW_ATTR_MAYBE_CUT) ? 0x80 : 0);
            memcpy(p, a.key, kl);
            p += kl;
            *p++ = a.val_type;
            if (str) {
                *p++ = sl;
                memcpy(p, a.str_val, sl);
            } else {
                const int32_t v = a.int_val;
                memcpy(p, &v, sizeof(v));
            }
        }
        len += 1u + kl + 1u + (str ? 1u + sl : sizeof(int32_t));
        n++;
    }
    if (buf) {
        auto* h  = reinterpret_cast<ShadowBlobHdr*>(buf);
        h->ver   = n > 255 ? SHADOW_ATTR_BLOB_V3 : SHADOW_ATTR_BLOB_VER;
        h->count = (uint8_t)n;
        h->_pad  = (uint16_t)(n >> 8);
        h->crc   = esp_rom_crc32_le(0, buf + sizeof(ShadowBlobHdr), len - sizeof(ShadowBlobHdr));
    }
    return len;
}

// The blob of `attrs` in a buffer from PSRAM, sized to fit; the caller frees it
// (heap_caps_free). Null when out of memory. Under s_mutex too: the heap's own
// lock is the only one taken inside, a leaf that never calls out.
static uint8_t* attr_blob_build(const ShadowAttr* attrs, uint16_t count, size_t* len) {
    *len = attr_blob_serialize(nullptr, attrs, count);
    auto* buf = static_cast<uint8_t*>(heap_caps_malloc(*len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (buf) attr_blob_serialize(buf, attrs, count);
    return buf;
}

// Records in a blob of any version.
static uint16_t blob_count(const ShadowBlobHdr* h) {
    return h->ver == SHADOW_ATTR_BLOB_V3 ? (uint16_t)(h->count | (h->_pad << 8)) : h->count;
}

// Decode a v1, v2 or v3 blob of `len` bytes into out[0 .. its count). False on a
// CRC mismatch or a record that runs past the end or leaves bytes over (F26).
static bool attr_blob_parse(const uint8_t* blob, size_t len, ShadowAttr* out) {
    const auto*    h   = reinterpret_cast<const ShadowBlobHdr*>(blob);
    const uint8_t* p   = blob + sizeof(ShadowBlobHdr);
    const uint8_t* end = blob + len;
    if (esp_rom_crc32_le(0, p, (uint32_t)(end - p)) != h->crc) return false;
    const uint16_t count = blob_count(h);
    for (uint16_t i = 0; i < count; i++) {
        ShadowAttr& a = out[i];
        memset(&a, 0, sizeof(a));
        if (h->ver == SHADOW_ATTR_BLOB_V1) {
            if (end - p < (ptrdiff_t)sizeof(ShadowAttrV1)) return false;
            ShadowAttrV1 r;
            memcpy(&r, p, sizeof(r));
            p += sizeof(r);
            const size_t kl = strnlen(r.key, sizeof(r.key));
            memcpy(a.key, r.key, kl);   // NUL from the memset
            if (kl == SHADOW_V1_KEY_CUT) a.flags = SHADOW_ATTR_MAYBE_CUT;
            a.val_type = r.val_type;
            if (r.val_type == VAL_STR) memcpy(a.str_val, r.str_val, strnlen(r.str_val, sizeof(r.str_val)));
            else a.int_val = r.int_val;
            continue;
        }
        if (end - p < 1) return false;
        const uint8_t kb = *p++;
        const uint8_t kl = kb & 0x7F;
        if (kl == 0 || kl >= ATTR_KEY_MAX || end - p < kl + 1) return false;
        if (kb & 0x80) a.flags = SHADOW_ATTR_MAYBE_CUT;
        memcpy(a.key, p, kl);
        p += kl;
        a.val_type = *p++;
        if (a.val_type == VAL_STR) {
            if (end - p < 1) return false;
            const uint8_t sl = *p++;
            if (sl >= ATTR_STR_MAX || end - p < sl) return false;
            memcpy(a.str_val, p, sl);
            p += sl;
        } else {
            if (end - p < (ptrdiff_t)sizeof(int32_t)) return false;
            int32_t v;
            memcpy(&v, p, sizeof(v));
            a.int_val = v;
            p += sizeof(v);
        }
    }
    return p == end;
}

// Caller holds s_mutex; `blob` was just serialized from `e`. False when flash
// already holds these bytes (nothing to write); else books them as written.
static bool persist_changed_locked(DeviceShadowEntry* e, const uint8_t* blob) {
    const uint32_t crc = reinterpret_cast<const ShadowBlobHdr*>(blob)->crc;
    e->nvs_attr_count = e->attr_count;
    if (e->nvs_crc_valid && crc == e->nvs_crc) return false;
    e->nvs_crc       = crc;
    e->nvs_crc_valid = true;
    return true;
}

// Flash half — tens to hundreds of ms incl. page erase, so it must run with
// s_mutex RELEASED (the pre-fix code committed under the lock from the radio
// RX path at :412 and across the whole sweep at :446, stalling readers, the
// radio path and — via the old occupancy callback — the FreeRTOS timer task).
static bool nvs_write_attr_blob(uint64_t ieee, const uint8_t* blob, size_t len) {
    if (!s_nvs) return false;
    char key[16];
    shadow_key(key, 'a', ieee);   // Q76: full 64-bit IEEE, base36
    esp_err_t err = nvs_set_blob(s_nvs, key, blob, len);
    if (err != ESP_OK) { ESP_LOGE(TAG, "nvs_set_blob attrs: %s", esp_err_to_name(err)); return false; }
    err = nvs_commit(s_nvs);
    if (err != ESP_OK) ESP_LOGE(TAG, "nvs_commit attrs: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

// Caller holds FlashOrder (it owns s_cfg_save_blob).
static bool nvs_save_config(uint64_t ieee, const DeviceConfig* cfg) {
    if (!s_nvs) return false;
    char key[16];
    shadow_key(key, 'c', ieee);   // Q76: full 64-bit IEEE, base36
    // T27: persist as [CfgBlobHdr][DeviceConfig] so nvs_load_config can reject
    // a torn / corrupt blob. Runs OUTSIDE s_mutex (leaf-lock rule).
    uint8_t* buf = s_cfg_save_blob;
    auto* h = reinterpret_cast<CfgBlobHdr*>(buf);
    h->ver  = SHADOW_CFG_BLOB_VER;
    h->_r0  = 0;
    h->_pad = 0;
    h->crc  = esp_rom_crc32_le(0, reinterpret_cast<const uint8_t*>(cfg), sizeof(DeviceConfig));
    memcpy(buf + sizeof(CfgBlobHdr), cfg, sizeof(DeviceConfig));
    esp_err_t err = nvs_set_blob(s_nvs, key, buf, sizeof(s_cfg_save_blob));
    if (err != ESP_OK) { ESP_LOGE(TAG, "nvs_set_blob config: %s", esp_err_to_name(err)); return false; }
    err = nvs_commit(s_nvs);
    if (err != ESP_OK) ESP_LOGE(TAG, "nvs_commit config: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

// F26 (FINDINGS.md): config setters previously hit NVS on every API call.
// Dedupe by CRC of the config bytes — a no-op re-push (e.g. SPA re-sending an
// unchanged config) skips the flash write entirely; a real change still
// persists before the setter returns, so no edit is ever lost. Split into a
// decide-under-lock half and a write-outside-lock half so the flash write
// never runs under s_mutex (leaf-lock rule).
struct CfgPersist {
    bool         need;
    uint64_t     ieee;
    uint32_t     crc;
    DeviceConfig cfg;    // snapshot — the entry may mutate again after unlock
};

// Caller holds s_mutex. Decides whether the (already-updated) entry config
// needs a flash write and snapshots it if so.
static void persist_config_prepare_locked(const DeviceShadowEntry* e, CfgPersist* out) {
    out->need = false;
    uint32_t crc = esp_rom_crc32_le(0, reinterpret_cast<const uint8_t*>(&e->config),
                                    sizeof(DeviceConfig));
    if (e->cfg_crc_valid && crc == e->cfg_crc) return;   // unchanged → no flash wear
    out->need = true;
    out->ieee = e->ieee;
    out->crc  = crc;
    out->cfg  = e->config;
}

// Caller must NOT hold s_mutex. Writes the snapshot, then re-locks briefly to
// commit the dedupe CRC on success (on failure the CRC stays stale, so the
// next setter call retries the write). Two concurrent setters race benignly:
// each NVS blob is internally consistent (own snapshot), last write wins.
static void persist_config_commit(const CfgPersist* p) {
    if (!p->need) return;
    if (!nvs_save_config(p->ieee, &p->cfg)) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_entry(p->ieee);
    if (e) {
        e->cfg_crc       = p->crc;
        e->cfg_crc_valid = true;
    }
    xSemaphoreGive(s_mutex);
}

// The attrs saved for `ieee`, v1 or v2, in a new PSRAM array the caller owns
// (*out; null when there are none). F26: read into a buffer sized to the blob,
// then validate version, length and CRC before trusting the payload. Any
// mismatch → discard (the entry starts empty and re-populates from live
// traffic) rather than load a truncated / corrupt final attr.
enum class AttrLoad : uint8_t {
    None,       // no record, or one that does not parse (discarded: the device re-populates it)
    Loaded,
    NoMemory,   // a record is there but PSRAM could not take it: it must not be overwritten
};
static AttrLoad nvs_load_attrs(uint64_t ieee, ShadowAttr** out, uint16_t* count) {
    *out   = nullptr;
    *count = 0;
    if (!s_nvs) return AttrLoad::None;
    char key[16];
    shadow_key(key, 'a', ieee);   // Q76: full 64-bit IEEE, base36
    size_t len = 0;
    if (nvs_get_blob(s_nvs, key, nullptr, &len) != ESP_OK) return AttrLoad::None;
    if (len < sizeof(ShadowBlobHdr) || len > SHADOW_ATTR_BLOB_MAX) {
        ESP_LOGW(TAG, "attr blob size invalid (%zu B) — discarding", len);
        return AttrLoad::None;
    }
    auto* blob = static_cast<uint8_t*>(heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!blob) return AttrLoad::NoMemory;
    const auto* h = reinterpret_cast<const ShadowBlobHdr*>(blob);
    ShadowAttr* attrs = nullptr;
    AttrLoad r = AttrLoad::Loaded;
    if (nvs_get_blob(s_nvs, key, blob, &len) != ESP_OK) {
        r = AttrLoad::None;
    } else if ((h->ver != SHADOW_ATTR_BLOB_V1 && h->ver != SHADOW_ATTR_BLOB_VER && h->ver != SHADOW_ATTR_BLOB_V3) ||
               blob_count(h) > DEVICE_SHADOW_ATTR_MAX) {
        ESP_LOGW(TAG, "attr blob ver / count invalid (ver=%u, %u) — discarding", h->ver, (unsigned)blob_count(h));
        r = AttrLoad::None;
    } else if (blob_count(h) && !(attrs = static_cast<ShadowAttr*>(heap_caps_malloc(
                                 blob_count(h) * sizeof(ShadowAttr), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)))) {
        r = AttrLoad::NoMemory;
    } else if (!attr_blob_parse(blob, len, attrs)) {
        ESP_LOGW(TAG, "attr blob v%u length / CRC mismatch — discarding", h->ver);
        r = AttrLoad::None;
    }
    if (r == AttrLoad::Loaded) {
        *out   = attrs;
        *count = blob_count(h);
    } else {
        heap_caps_free(attrs);
    }
    heap_caps_free(blob);
    return r;
}

// Boot restore only (single task: it owns s_cfg_load_blob).
static bool nvs_load_config(uint64_t ieee, DeviceConfig* out) {
    if (!s_nvs) return false;
    char key[16];
    shadow_key(key, 'c', ieee);   // Q76: full 64-bit IEEE, base36

    // T27: validate version, exact length, and CRC before trusting the blob —
    // mirrors nvs_load_attrs (F26). On any mismatch return false so the entry
    // keeps its defaults and re-populates from the SPA / live traffic, instead
    // of loading garbage filter counts that over-read the pipeline arrays.
    uint8_t* buf = s_cfg_load_blob;
    size_t len = sizeof(s_cfg_load_blob);
    if (nvs_get_blob(s_nvs, key, buf, &len) != ESP_OK) return false;   // a longer blob too
    const auto* h = reinterpret_cast<const CfgBlobHdr*>(buf);
    const size_t want = len < sizeof(CfgBlobHdr)             ? 0
                      : h->ver == SHADOW_CFG_BLOB_V1         ? sizeof(DeviceConfigV1)
                      : h->ver == SHADOW_CFG_BLOB_VER        ? sizeof(DeviceConfig) : 0;
    if (!want || len != sizeof(CfgBlobHdr) + want) {
        ESP_LOGW(TAG, "config blob ver/size invalid (%zu B) — discarding", len);
        return false;
    }
    const uint8_t* pay = buf + sizeof(CfgBlobHdr);
    if (esp_rom_crc32_le(0, pay, want) != h->crc) {
        ESP_LOGW(TAG, "config blob CRC mismatch — discarding");
        return false;
    }
    if (h->ver == SHADOW_CFG_BLOB_VER) {
        memcpy(out, pay, sizeof(DeviceConfig));
    } else {   // v1: the same fields, filter keys 28 wide
        DeviceConfigV1 v;
        memcpy(&v, pay, sizeof(v));
        *out = DeviceConfig{};
        out->debounce_ms           = v.debounce_ms;
        out->throttle_ms           = v.throttle_ms;
        out->last_seen_enabled     = v.last_seen_enabled;
        out->optimistic            = v.optimistic;
        out->filtered_count        = v.filtered_count;
        out->debounce_ignore_count = v.debounce_ignore_count;
        for (uint8_t i = 0; i < DEVICE_CONFIG_FILTER_MAX; i++) {
            memcpy(out->filtered[i], v.filtered[i], strnlen(v.filtered[i], sizeof(v.filtered[i])));
            memcpy(out->debounce_ignore[i], v.debounce_ignore[i],
                   strnlen(v.debounce_ignore[i], sizeof(v.debounce_ignore[i])));
        }
        out->occupancy_timeout_s   = v.occupancy_timeout_s;
        out->occupancy_timeout_set = v.occupancy_timeout_set;
    }
    cfg_clamp_counts(out);   // defence-in-depth even on a CRC-valid blob
    return true;
}

// The ONLY persistence hook on the hot paths. Pre-fix, eligible entries were
// written to flash inline (under s_mutex, on the radio RX path — :412); now
// every attr write is deferred to the task_shadow sweep, which honours
// NVS_MIN_INTERVAL_S per device unless `force` and runs the flash I/O with
// the lock released. Worst-case added persistence latency: one sweep period
// (SWEEP_PERIOD_MS). Caller holds s_mutex.
static void mark_attrs_dirty(DeviceShadowEntry* e, bool force = false) {
    e->nvs_dirty = true;
    if (force) e->nvs_force = true;
}

// ── Shadow table lookup ───────────────────────────────────────────────────

static DeviceShadowEntry* find_entry(uint64_t ieee) {
    for (uint16_t i = 0; i < s_count; i++) {
        if (s_shadow[i].ieee == ieee) return &s_shadow[i];
    }
    return nullptr;
}

static DeviceShadowEntry* find_or_create_entry(uint64_t ieee) {
    DeviceShadowEntry* e = find_entry(ieee);
    if (e) return e;
    if (s_count >= ZAP_MAX_DEVICES) return nullptr;
    e = &s_shadow[s_count++];
    memset(e, 0, sizeof(DeviceShadowEntry));
    e->ieee = ieee;
    e->config.last_seen_enabled = true;
    e->transition_ds = 0xFFFF;   // none (memset left 0, which would mean "instant")
    return e;
}

// A zeroed slot at attrs[attr_count], counted. The array grows 16 slots at a
// time in PSRAM up to DEVICE_SHADOW_ATTR_MAX, so a small device pays for 16.
// Null at the cap or out of memory. Caller holds s_mutex: the heap's own lock is
// the only one taken inside, a leaf that never calls out (leaf-lock rule kept).
static ShadowAttr* attr_slot_append(DeviceShadowEntry* e) {
    if (e->attr_count == e->attr_cap) {
        if (e->attr_cap == DEVICE_SHADOW_ATTR_MAX) return nullptr;
        const size_t cap = e->attr_cap + 16u < DEVICE_SHADOW_ATTR_MAX ? e->attr_cap + 16u : DEVICE_SHADOW_ATTR_MAX;
        auto* p = static_cast<ShadowAttr*>(
            heap_caps_realloc(e->attrs, cap * sizeof(ShadowAttr), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!p) return nullptr;
        e->attrs    = p;
        e->attr_cap = (uint16_t)cap;
    }
    ShadowAttr* sa = &e->attrs[e->attr_count++];
    memset(sa, 0, sizeof(*sa));
    return sa;
}

// Give back an entry's attr slots and debounce buffer (both PSRAM). Caller holds s_mutex.
// ── Long texts (device_shadow.h, round 2026-12-07 C10) ───────────────────
// kLongTexts entries (~72 B each), made in PSRAM at the first long text; each
// text in a PSRAM block of its own length + 1. All under s_mutex: RAM work and
// the heap's own lock only, as attr_blob_build.
struct LongText {
    uint64_t ieee;                 // 0 = free
    char     key[ATTR_KEY_MAX];
    uint32_t hash;                 // what the slot's marker carries
    uint32_t seq;                  // put order: the smallest gives way when the table is full
    uint16_t len;
    bool     json;                 // JSON text (device_shadow_text_put `json`)
    char*    text;
};
static LongText* s_long     = nullptr;
static uint32_t  s_long_seq = 0;

static uint32_t long_hash(const char* s, size_t n) {   // FNV-1a
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ static_cast<uint8_t>(s[i])) * 16777619u;
    return h;
}

static LongText* long_find_locked(uint64_t ieee, const char* key) {
    for (uint8_t i = 0; s_long && i < kLongTexts; i++)
        if (s_long[i].ieee == ieee && ieee && strncmp(s_long[i].key, key, ATTR_KEY_MAX) == 0) return &s_long[i];
    return nullptr;
}

// The device's long text for `key`, or every one of its texts (key null).
static void long_drop_locked(uint64_t ieee, const char* key) {
    for (uint8_t i = 0; s_long && i < kLongTexts; i++) {
        LongText& t = s_long[i];
        if (t.ieee != ieee || !ieee || (key && strncmp(t.key, key, ATTR_KEY_MAX) != 0)) continue;
        heap_caps_free(t.text);
        memset(&t, 0, sizeof(t));
    }
}

bool device_shadow_text_put(uint64_t ieee, const char* key, const char* text, size_t len, char* slot, bool json) {
    if (!key || !text || !slot || len >= ZHAC_TEXT_MAX) return false;
    // A short text that starts with a mark byte (a set-path text cannot be told from a marker otherwise, review M7)
    // goes to the table like a long one.
    if (len < ATTR_STR_MAX && !json && !(len && (text[0] == kZclLongMark || text[0] == kZclJsonMark))) {
        memcpy(slot, text, len);
        slot[len] = '\0';
        if (s_long && s_mutex) {
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            long_drop_locked(ieee, key);
            xSemaphoreGive(s_mutex);
        }
        return true;
    }
    if (!s_mutex || !ieee) return false;
    const uint32_t h = long_hash(text, len) ^ (json ? 0x5bd1e995u : 0u);   // JSON or not is part of the value
    bool ok = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (!s_long) {
        s_long = static_cast<LongText*>(heap_caps_calloc(kLongTexts, sizeof(LongText), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    LongText* t = long_find_locked(ieee, key);
    for (uint8_t i = 0; !t && s_long && i < kLongTexts; i++) {   // a free entry, else the oldest
        if (!s_long[i].ieee) t = &s_long[i];
    }
    if (!t && s_long) {
        t = &s_long[0];
        for (uint8_t i = 1; i < kLongTexts; i++)
            if (s_long[i].seq < t->seq) t = &s_long[i];
    }
    if (t && t->ieee && (t->ieee != ieee || strncmp(t->key, key, ATTR_KEY_MAX) != 0)) {
        ESP_LOGW(TAG, "long-text table full: 0x%016llX %s gives way", (unsigned long long)t->ieee, t->key);
        heap_caps_free(t->text);
        memset(t, 0, sizeof(*t));
    }
    if (t) {
        char* buf = t->text;
        if (!buf || t->len != len) {
            buf = static_cast<char*>(heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (buf) heap_caps_free(t->text);
        }
        if (buf) {
            memcpy(buf, text, len);
            buf[len] = '\0';
            t->text = buf;
            t->len  = static_cast<uint16_t>(len);
            t->json = json;
            t->hash = h;
            t->seq  = ++s_long_seq;
            t->ieee = ieee;
            strncpy(t->key, key, ATTR_KEY_MAX - 1);
            t->key[ATTR_KEY_MAX - 1] = '\0';
            ok = true;
        }
    }
    xSemaphoreGive(s_mutex);
    if (ok) snprintf(slot, ATTR_STR_MAX, "%c%08lx", kZclLongMark, static_cast<unsigned long>(h));
    return ok;
}

bool device_shadow_text(uint64_t ieee, const char* key, const char* str_val, ShadowText* out) {
    if (!out || !str_val) return false;
    const size_t n = strnlen(str_val, ATTR_STR_MAX);   // a slot need not end in NUL
    if (n != kZclLongMarkLen || str_val[0] != kZclLongMark) {
        memcpy(out->small, str_val, n);
        out->small[n] = '\0';
        out->s   = out->small;
        out->len = n;
        return true;
    }
    // A marker: the key's text as the table holds it now (a newer one than the
    // marker's, when the pipeline held that report back, is still the latest).
    if (!key || !s_mutex) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const LongText* t = long_find_locked(ieee, key);
    char* copy = t ? static_cast<char*>(heap_caps_malloc(t->len + 1u, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) : nullptr;
    if (copy) {
        memcpy(copy, t->text, t->len + 1u);
        out->len  = t->len;
        out->json = t->json;
    }
    xSemaphoreGive(s_mutex);
    if (!copy) return false;
    out->owned = copy;
    out->s     = copy;
    return true;
}

bool device_shadow_text_copy(uint64_t ieee, const char* key, const char* str_val, char* out, size_t cap) {
    if (!out || !str_val || !cap) return false;
    const size_t n = strnlen(str_val, ATTR_STR_MAX);
    if (n != kZclLongMarkLen || str_val[0] != kZclLongMark) {
        if (n >= cap) return false;
        memcpy(out, str_val, n);
        out[n] = '\0';
        return true;
    }
    if (!key || !s_mutex) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const LongText* t = long_find_locked(ieee, key);
    const bool ok = t && t->len < cap;
    if (ok) memcpy(out, t->text, t->len + 1u);
    xSemaphoreGive(s_mutex);
    return ok;
}

static void entry_free_bufs(DeviceShadowEntry* e) {
    long_drop_locked(e->ieee, nullptr);   // its long texts (clear_attrs, remove)
    heap_caps_free(e->attrs);
    heap_caps_free(e->pending);
    e->attrs      = nullptr;
    e->pending    = nullptr;
    e->attr_cap   = 0;
    e->attr_count = 0;
}

// The "no motion" interval in force: the user's choice, else the definition's.
static uint16_t occupancy_interval(const DeviceShadowEntry* e) {
    return device_shadow_occupancy_effective(e->config, e->occupancy_default_s);
}

// ── Forward declarations ─────────────────────────────────────────────────
static void upsert_cache(DeviceShadowEntry* e, const ZclAttribute* attrs, uint8_t count);

// ── Staged ZCL_ATTR events ────────────────────────────────────────────────
// Pre-fix, emit_zcl_attr() published to the event bus while holding s_mutex
// (:334). Surviving attrs are now staged into s_staged under the lock and
// published only after xSemaphoreGive — see the lock-discipline block above.
// One shared buffer (s_emit_mutex owns it) instead of per-call stack arrays:
// at 152 B per ZclAttribute a 32-slot array is ~4.9 KB, too rich for tasks
// whose stacks were sized after the apply_pipeline statics were carved out
// (the old 8 KB zcl_attr overflow), so it lives in PSRAM like the table.
// Staging is per-device: publish before staging a different entry.
struct StagedAttrs {
    uint64_t     ieee;
    uint8_t      count;
    ZclAttribute attrs[SHADOW_BATCH_MAX];
};
EXT_RAM_BSS_ATTR static StagedAttrs s_staged;

// Truncation accounting for stage_attrs(): attrs past SHADOW_BATCH_MAX in one
// staging window are dropped from the ZCL_ATTR event stream only (the cache
// upsert has already run, so RAM/NVS state is unaffected). Counter is
// volatile for debugger/console reads; it is only mutated under s_emit_mutex.
static volatile uint32_t s_staged_drop_count  = 0;
static bool              s_staged_drop_logged = false;

// Caller holds s_emit_mutex (asserted) + s_mutex.
static void stage_attrs(const DeviceShadowEntry* e, const ZclAttribute* attrs, uint8_t count) {
    configASSERT(xSemaphoreGetMutexHolder(s_emit_mutex) == xTaskGetCurrentTaskHandle());
    // Staging is per-device (see the StagedAttrs block comment): callers must
    // publish_staged() before staging a different entry, or the earlier
    // entry's attrs would be mis-attributed to this ieee.
    configASSERT(s_staged.count == 0 || s_staged.ieee == e->ieee);
    s_staged.ieee = e->ieee;
    for (uint8_t i = 0; i < count; i++) {
        if (s_staged.count >= SHADOW_BATCH_MAX) {
            // No compound-assign on volatile (deprecated since C++20).
            s_staged_drop_count = s_staged_drop_count + (uint32_t)(count - i);
            if (!s_staged_drop_logged) {
                s_staged_drop_logged = true;
                ESP_LOGW(TAG, "staged attr buffer full (%u) — dropping %u ZCL_ATTR "
                              "event(s); cache state unaffected (total dropped %u)",
                         (unsigned)SHADOW_BATCH_MAX, (unsigned)(count - i),
                         (unsigned)s_staged_drop_count);
            }
            break;
        }
        s_staged.attrs[s_staged.count++] = attrs[i];
    }
}

// Caller holds s_emit_mutex (asserted) and must have RELEASED s_mutex.
// Publishes the staged attrs and resets the buffer. `type` selects the event
// type: ZCL_ATTR for confirmed device reports (default), SHADOW_OPTIMISTIC for
// command-driven optimistic writes (relayed to the gateway but not to rules).
static void publish_staged(EventType type = EventType::ZCL_ATTR) {
    configASSERT(xSemaphoreGetMutexHolder(s_emit_mutex) == xTaskGetCurrentTaskHandle());
    for (uint8_t i = 0; i < s_staged.count; i++) {
        const ZclAttribute& a = s_staged.attrs[i];
        Event ev{};
        ev.type = type;
        ZclAttrEvent* payload = reinterpret_cast<ZclAttrEvent*>(ev.data);
        payload->ieee     = s_staged.ieee;
        payload->val_type = a.val_type;
        payload->cluster  = a.cluster;
        payload->attr_id  = a.attr_id;
        payload->more     = i + 1 < s_staged.count;   // the report's last attr: 0
        payload->hop      = a.hop;
        // memcpy + explicit NUL avoids the -Wstringop-truncation noise
        // -O2 emits when strncpy's dest size equals the source's worst-
        // case length (the next-line NUL keeps it correct, but gcc's
        // analysis can't prove that).
        memcpy(payload->key, a.key, ATTR_KEY_MAX - 1);
        payload->key[ATTR_KEY_MAX - 1] = '\0';
        if (a.val_type == VAL_STR) {
            memcpy(payload->str_val, a.str_val, ATTR_STR_MAX);
        } else {
            payload->int_val = a.int_val;
        }
        event_bus_publish(ev);
    }
    s_staged.count = 0;
}

// ── Debounce timer callback ──────────────────────────────────────────────

// Log-once for the queue-full fallback below (parity with the occupancy
// callback). File-scope volatile: written on the timer service task, read
// anywhere; it only gates log spam, so racy exactness is fine.
static volatile bool s_debounce_q_full_logged = false;

static void debounce_timer_cb(TimerHandle_t xTimer) {
    DeviceShadowEntry* e = static_cast<DeviceShadowEntry*>(pvTimerGetTimerID(xTimer));
    ShadowTaskMsg msg{ e->ieee, ShadowMsgKind::DebounceFlush };
    if (xQueueSend(s_task_queue, &msg, 0) != pdTRUE) {
        e->debounce_pending_flush = true;
        if (!s_debounce_q_full_logged) {
            s_debounce_q_full_logged = true;
            ESP_LOGW(TAG, "shadow task queue full — debounce flush deferred to sweep");
        }
    }
}

// ── Occupancy timeout callback ───────────────────────────────────────────

// Runs on the SHARED FreeRTOS timer service task. Pre-fix (:248) it blocked
// here on s_mutex with portMAX_DELAY — while an NVS sweep held the lock,
// every software timer in the firmware froze. Now lock-free: zero-timeout
// enqueue; task_shadow does the locked work. On a full queue, fall back to a
// per-entry flag the SWEEP_PERIOD_MS sweep picks up — nothing is dropped, the timeout
// just lands one sweep late. The unlocked flag store targets the entry through
// the timer's ID pointer, which device_shadow_remove() keeps consistent — it
// deletes a removed entry's timers before reclaiming the slot and re-points a
// relocated entry's timer ID to the new address — so the store never lands on a
// live but wrong entry (a store racing the reclaim hits the zeroed tail slot,
// which find_or_create_entry re-zeroes on reuse). Same pattern as
// debounce_pending_flush.
static void occupancy_timeout_cb(TimerHandle_t timer) {
    DeviceShadowEntry* e = static_cast<DeviceShadowEntry*>(pvTimerGetTimerID(timer));
    ShadowTaskMsg msg{ e->ieee, ShadowMsgKind::OccupancyTimeout };
    if (xQueueSend(s_task_queue, &msg, 0) != pdTRUE) {
        e->occupancy_timeout_pending = true;
        static bool s_q_full_logged = false;
        if (!s_q_full_logged) {
            s_q_full_logged = true;
            ESP_LOGW(TAG, "shadow task queue full — occupancy timeout deferred to sweep");
        }
    }
}

// "No motion since" count ran out: same lock-free hop as the occupancy TTL.
static void no_occ_timer_cb(TimerHandle_t timer) {
    DeviceShadowEntry* e = static_cast<DeviceShadowEntry*>(pvTimerGetTimerID(timer));
    ShadowTaskMsg msg{ e->ieee, ShadowMsgKind::NoOccupancySince };
    if (xQueueSend(s_task_queue, &msg, 0) != pdTRUE) e->no_occ_pending = true;
}

// A key's reset ran out (vibration, running): same lock-free hop as the occupancy TTL.
static void reset_timer_cb(TimerHandle_t timer) {
    DeviceShadowEntry* e = static_cast<DeviceShadowEntry*>(pvTimerGetTimerID(timer));
    ShadowTaskMsg msg{ e->ieee, ShadowMsgKind::ResetTimeout };
    if (xQueueSend(s_task_queue, &msg, 0) != pdTRUE) e->reset_pending = true;
}

// Synthetic <key>=0 once the definition's reset runs out (z2m publishes {vibration: false} / {running: false}). Runs
// on task_shadow; caller holds s_emit_mutex + s_mutex and publishes after release. An armed timer means a newer
// <key>=1 re-armed it after this message was queued (as occupancy_apply_locked).
static void reset_apply_locked(DeviceShadowEntry* e) {
    e->reset_pending = false;
    if (e->reset_default_s == 0) return;
    if (e->reset_timer && xTimerIsTimerActive(e->reset_timer)) return;
    ZclAttribute synthetic{};
    // One call per literal key: the copy's length is then known (-Wstringop-truncation on the firmware build).
    if (e->reset_key == KEY_RUNNING) zcl_attr_set_int(&synthetic, KEY_RUNNING, 0, VAL_BOOL);
    else                             zcl_attr_set_int(&synthetic, KEY_VIBRATION, 0, VAL_BOOL);
    synthetic.cluster = 0xFFFF;   // synthetic, no ZCL attribute behind it
    synthetic.attr_id = 0xFFFF;
    upsert_cache(e, &synthetic, 1);
    stage_attrs(e, &synthetic, 1);
    mark_attrs_dirty(e);
}

// Seconds in ticks. Not pdMS_TO_TICKS(s * 1000): its product with the tick rate wraps above 71 minutes.
static TickType_t ticks_of_s(uint16_t s) { return (TickType_t)((uint64_t)s * configTICK_RATE_HZ); }

// (Re)start one of the entry's one-shot timers, created on first use, for `s` seconds. False: it does not run (no
// timer heap, or its task kept the command queue full). Changing the period starts the timer. Caller holds s_mutex,
// which the timer task never takes: the short wait lets it drain the queue when a boot starts many in a row.
static bool arm_reset(TimerHandle_t* t, const char* name, DeviceShadowEntry* e, uint16_t s, TimerCallbackFunction_t cb) {
    if (!*t) *t = xTimerCreate(name, ticks_of_s(s), pdFALSE, static_cast<void*>(e), cb);
    return *t && xTimerChangePeriod(*t, ticks_of_s(s), pdMS_TO_TICKS(20)) == pdPASS;
}

// Carry out one NoOccupancySince step. Caller holds s_emit_mutex + s_mutex
// and publishes after release (a step that publishes stages a ZCL_ATTR, so
// rules see `no_occupancy_since` like any reported attribute).
static void no_occ_do_locked(DeviceShadowEntry* e, const NoOccupancySince::Step& s) {
    if (s.disarm && e->no_occ_timer) xTimerStop(e->no_occ_timer, 0);
    if (s.arm) {
        if (!arm_reset(&e->no_occ_timer, "no_occ", e, e->no_occ.interval_s, no_occ_timer_cb))
            e->no_occ.counting = false;   // no timer heap: nothing will fire
    }
    if (s.publish) {
        ZclAttribute synthetic{};
        zcl_attr_set_int(&synthetic, KEY_NO_OCC_SINCE, s.value, VAL_INT);
        synthetic.cluster = 0x0406;
        synthetic.attr_id = 0xFFFF;   // synthetic, no ZCL attribute behind it
        upsert_cache(e, &synthetic, 1);
        stage_attrs(e, &synthetic, 1);
        mark_attrs_dirty(e);
    }
}

static void no_occ_fire_locked(DeviceShadowEntry* e) {
    e->no_occ_pending = false;
    // Re-armed between the timer's enqueue and this drain (motion, then a new
    // "no motion"): this message belongs to the count that motion cancelled.
    if (e->no_occ_timer && xTimerIsTimerActive(e->no_occ_timer)) return;
    no_occ_do_locked(e, e->no_occ.on_timer());
}

// Synthetic occupancy=0 once the per-device TTL expires. Runs on task_shadow.
// Caller holds s_emit_mutex + s_mutex and publishes after release. Q17
// (QWEN_FINDINGS triage): persistence stays deferred — mark dirty only, the
// sweep writes flash outside the lock.
static void occupancy_apply_locked(DeviceShadowEntry* e) {
    e->occupancy_timeout_pending = false;
    if (occupancy_interval(e) == 0) return;
    // A fresh occupancy=1 report may have re-armed the TTL timer between the
    // timeout enqueue and this drain (the queue hop adds up to one sweep
    // period) — synthesizing occupancy=0 now would clobber live state. An
    // armed timer means the timeout that queued this message is obsolete.
    // (The old run-in-callback code had the same race, just a narrower
    // window; this closes it.)
    if (e->occupancy_timer && xTimerIsTimerActive(e->occupancy_timer)) return;

    // Every occupancy key the device has: `occupancy`, and each channel z2m names (occupancy_left, occupancy_2:
    // zcl_attr_key_channel). One TTL for them all, restarted by any: ponytail, a channel clears up to one interval
    // late while another keeps seeing motion; a TTL per channel if that matters.
    for (uint16_t j = 0; j < e->attr_count; j++) {
        if (zcl_attr_key_channel(e->attrs[j].key, KEY_OCCUPANCY) < 0) continue;
        ZclAttribute synthetic{};
        // The key is in the cache: upsert keeps j's place. Copied whole (both ATTR_KEY_MAX, NUL-terminated): through
        // zcl_attr_set_int's strncpy the P4 build's -Wstringop-truncation fires once inlining changes (W6-H4).
        zcl_attr_set_int(&synthetic, "", 0, VAL_BOOL);
        std::memcpy(synthetic.key, e->attrs[j].key, sizeof(synthetic.key));
        synthetic.cluster = 0x0406;
        synthetic.attr_id = 0x0000;
        upsert_cache(e, &synthetic, 1);
        stage_attrs(e, &synthetic, 1);
    }
    mark_attrs_dirty(e);
    no_occ_do_locked(e, e->no_occ.on_occupancy(false));

    ESP_LOGD(TAG, "occ_ttl: 0x%014llX — synthetic occupancy=0",
             (unsigned long long)(e->ieee & 0x00FFFFFFFFFFFFFFULL));
}

// ── Cache upsert ──────────────────────────────────────────────────────────

// The whole key `full` (longer than 27 characters) arrived: retire the cut copy
// the old firmware kept of it (SHADOW_ATTR_MAYBE_CUT, exactly its first 27), so it
// does not stay on the page, MQTT, HA and the cloud with a stale value. Marks the
// entry dirty: the saved record is rewritten without it. Caller holds s_mutex.
static void drop_cut_key(DeviceShadowEntry* e, const char* full) {
    for (uint16_t j = 0; j < e->attr_count; j++) {
        const ShadowAttr& a = e->attrs[j];
        if (!(a.flags & SHADOW_ATTR_MAYBE_CUT) || strnlen(a.key, ATTR_KEY_MAX) != SHADOW_V1_KEY_CUT ||
            strncmp(a.key, full, SHADOW_V1_KEY_CUT) != 0)
            continue;
        memmove(&e->attrs[j], &e->attrs[j + 1], (size_t)(e->attr_count - j - 1) * sizeof(e->attrs[0]));
        e->attr_count--;
        mark_attrs_dirty(e);
        return;   // one cut copy at most: the old firmware kept one slot per cut name
    }
}

static ZclAttribute* find_held(PendingState* ps, const char* key) {
    for (uint8_t j = 0; j < ps->pending_count; j++)
        if (strncmp(ps->pending[j].key, key, ATTR_KEY_MAX) == 0) return &ps->pending[j];
    return nullptr;
}

// A value written to the cache now (a command's, "no motion" by the hub's timer) is newer than the one a throttle
// window holds for the key: the held one must not undo it when the window ends. An equal one stays: it is the device's
// report, which the rules have not seen yet. `now` null = the key goes. Caller holds s_mutex.
static void drop_held(DeviceShadowEntry* e, const char* key, const ZclAttribute* now) {
    ZclAttribute* h = e->pending && e->config.debounce_ms == 0 ? find_held(e->pending, key) : nullptr;
    if (!h) return;
    if (now && h->val_type == now->val_type &&
        (h->val_type == VAL_STR ? strncmp(h->str_val, now->str_val, ATTR_STR_MAX) == 0 : h->int_val == now->int_val))
        return;
    *h = e->pending->pending[--e->pending->pending_count];
}

static void upsert_cache(DeviceShadowEntry* e, const ZclAttribute* attrs, uint8_t count) {
    uint32_t now_s = (uint32_t)(xTaskGetTickCount() / configTICK_RATE_HZ);
    for (uint8_t i = 0; i < count; i++) {
        drop_held(e, attrs[i].key, &attrs[i]);
        if (zcl_attr_key_is_secret(attrs[i].key)) continue;   // staged and published, never kept (ZR-06)
        bool found = false;
        for (uint16_t j = 0; j < e->attr_count; j++) {
            if (strncmp(e->attrs[j].key, attrs[i].key, ATTR_KEY_MAX) == 0) {
                e->attrs[j].val_type = attrs[i].val_type;
                if (attrs[i].val_type == VAL_STR) {
                    memcpy(e->attrs[j].str_val, attrs[i].str_val, ATTR_STR_MAX);
                } else {
                    e->attrs[j].int_val = attrs[i].int_val;
                }
                e->attrs[j].ts = now_s;
                e->attrs[j].flags &= (uint8_t)~SHADOW_ATTR_MAYBE_CUT;   // reported by this name: a real key
                found = true;
                break;
            }
        }
        if (found) continue;
        if (strnlen(attrs[i].key, ATTR_KEY_MAX) > SHADOW_V1_KEY_CUT) drop_cut_key(e, attrs[i].key);
        if (ShadowAttr* sa = attr_slot_append(e)) {
            strncpy(sa->key, attrs[i].key, ATTR_KEY_MAX - 1);
            sa->key[ATTR_KEY_MAX - 1] = '\0';
            sa->val_type = attrs[i].val_type;
            if (attrs[i].val_type == VAL_STR) {
                memcpy(sa->str_val, attrs[i].str_val, ATTR_STR_MAX);
            } else {
                sa->int_val = attrs[i].int_val;
            }
            sa->ts = now_s;
        } else if (!e->attr_overflow_logged) {
            // T27 (FINDINGS §9, SHA-F-overflow): the per-device cache holds at
            // most DEVICE_SHADOW_ATTR_MAX distinct keys (or what PSRAM gives).
            // A new key past it is dropped. We log ONCE per device (gated by
            // attr_overflow_logged, reset by clear/remove) so this is
            // diagnosable without per-frame spam on the radio RX path. We
            // deliberately do NOT auto-evict to make room: the obvious
            // eviction target ("_"-prefixed diagnostics) includes internal
            // bookkeeping like KEY_LAST_SEEN that the occupancy/last_seen logic
            // depends on, so silent eviction would trade a visible dropped-attr
            // for a subtle correctness bug. Runs under s_mutex; ESP_LOGW is
            // non-blocking and the flag write is single-threaded under the
            // leaf lock (no extra sync needed).
            e->attr_overflow_logged = true;
            ESP_LOGW(TAG, "attr cache %s (%u slots) ieee=0x%016llX — "
                          "dropping new key '%.*s' (and any further new "
                          "keys for this device)",
                     e->attr_count == DEVICE_SHADOW_ATTR_MAX ? "full" : "out of memory",
                     (unsigned)e->attr_count,
                     (unsigned long long)e->ieee,
                     (int)ATTR_KEY_MAX, attrs[i].key);
        }
    }
}

// ── Apply pipeline and stage surviving attrs ──────────────────────────────

static void flush_pending_entry_locked(DeviceShadowEntry* e);

static void apply_pipeline_and_stage(DeviceShadowEntry* e,
                                      const ZclAttribute* attrs, uint8_t count)
{
    // `ZclAttribute` grew in the 2026-04-20 attr_keys drop (152 B today).
    // Three 32-slot local arrays would chew ~14 KB of the zcl_attr task's
    // 8 KB stack — overflow observed on Xiaomi cube interview (at 84 B).
    // Caller holds `s_mutex` for the entire duration of this function so
    // `static` buffers are safe (single-threaded access guaranteed); they
    // are fully consumed (staged/upserted) before the lock is released.
    // PSRAM (EXT_RAM_BSS_ATTR): ~19.5 KB across the four 32-slot arrays —
    // warm path (per-report staging, not ISR/DMA), internal DRAM is tighter.
    EXT_RAM_BSS_ATTR static ZclAttribute filtered[SHADOW_BATCH_MAX];
    uint8_t n = shadow_pipeline_filter(&e->config, attrs, count, filtered, SHADOW_BATCH_MAX);
    if (n == 0) return;

    if (const uint16_t occ_s = occupancy_interval(e); occ_s > 0) {
        for (uint8_t i = 0; i < n; i++) {
            if (zcl_attr_key_channel(filtered[i].key, KEY_OCCUPANCY) >= 0   // a channel's too (occupancy_left)
                && filtered[i].int_val == 1) {
                arm_reset(&e->occupancy_timer, "occ_ttl", e, occ_s, occupancy_timeout_cb);
                break;
            }
        }
    }

    // "No motion since" follows the device's motion: any of its occupancy keys (occupancy, or each channel's,
    // occupancy_left ...) true, this report's values over the cache's.
    bool occ_reported = false, occupied = false;
    auto in_report = [&](const char* key) {
        for (uint8_t i = 0; i < n; i++) if (strncmp(filtered[i].key, key, ATTR_KEY_MAX) == 0) return true;
        return false;
    };
    for (uint8_t i = 0; i < n; i++) {
        if (zcl_attr_key_channel(filtered[i].key, KEY_OCCUPANCY) < 0) continue;
        occ_reported = true;
        occupied = occupied || filtered[i].int_val != 0;
    }
    for (uint16_t j = 0; occ_reported && !occupied && j < e->attr_count; j++)
        occupied = zcl_attr_key_channel(e->attrs[j].key, KEY_OCCUPANCY) >= 0 && e->attrs[j].int_val != 0 &&
                   !in_report(e->attrs[j].key);
    if (occ_reported) no_occ_do_locked(e, e->no_occ.on_occupancy(occupied));

    if (const uint16_t reset_s = e->reset_default_s; reset_s > 0) {
        const char* const rkey = e->reset_key ? e->reset_key : KEY_VIBRATION;
        for (uint8_t i = 0; i < n; i++) {
            if (strncmp(filtered[i].key, rkey, ATTR_KEY_MAX) != 0) continue;
            // running = false stops the count (z2m tuya_cover clears its timer on every movement report); a vibration
            // sensor reports only vibration = true.
            if (filtered[i].int_val == 0 && rkey == KEY_RUNNING && e->reset_timer) xTimerStop(e->reset_timer, 0);
            if (filtered[i].int_val == 1) {
                arm_reset(&e->reset_timer, "reset_ttl", e, reset_s, reset_timer_cb);
                break;
            }
        }
    }

    uint32_t now_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);

    // The buffer of held reports is allocated when the first one meets it (PSRAM, ~4.9 KB): most devices use neither
    // debounce nor throttle. Out of memory: reports pass at once.
    if ((e->config.debounce_ms > 0 || e->config.throttle_ms > 0) && !e->pending)
        e->pending = static_cast<PendingState*>(
            heap_caps_calloc(1, sizeof(PendingState), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));

    if (e->config.debounce_ms > 0 && e->pending) {
        EXT_RAM_BSS_ATTR static ZclAttribute bypass[SHADOW_BATCH_MAX];
        uint8_t bypass_count = 0;
        EXT_RAM_BSS_ATTR static ZclAttribute merge[SHADOW_BATCH_MAX];
        uint8_t merge_count = 0;

        for (uint8_t i = 0; i < n; i++) {
            int8_t bi = shadow_pipeline_debounce_bypass(&e->config, e->pending, &filtered[i]);
            if (bi >= 0) {
                bypass[bypass_count++] = filtered[i];
            } else {
                merge[merge_count++] = filtered[i];
            }
        }

        if (merge_count > 0)
            shadow_pipeline_merge_pending(&e->config, e->pending, merge, merge_count);

        if (!e->debounce_timer) {
            e->debounce_timer = xTimerCreate("dbounce",
                pdMS_TO_TICKS(e->config.debounce_ms), pdFALSE,
                static_cast<void*>(e), debounce_timer_cb);
        }
        if (e->debounce_timer) {
            xTimerReset(e->debounce_timer, 0);
        } else {
            // Creation failed (timer heap exhausted) — pre-fix this fell
            // through to xTimerReset(NULL) and tripped configASSERT (:396).
            // Guard like the occupancy timer above, but also flag the entry:
            // without a timer the merged attrs would sit in `pending`
            // forever, so let the SWEEP_PERIOD_MS sweep flush them (debounce
            // degrades to ~sweep latency, nothing is dropped).
            e->debounce_pending_flush = true;
        }

        if (bypass_count > 0) {
            upsert_cache(e, bypass, bypass_count);
            stage_attrs(e, bypass, bypass_count);
        }

    } else if (e->config.throttle_ms > 0 && e->pending &&
               (e->pending->pending_count > 0 ||
                !shadow_pipeline_throttle_pass(&e->config, &e->throttle_last_ms, now_ms))) {
        // Inside the window: held, the last value of each key, until it ends, then sent together. Dropping them lost
        // most keys of a sensor that sends one key per frame, 40 ms apart (_TZE200_mja3fuja: 2 % of co2 got through).
        uint8_t fresh = 0;
        for (uint8_t i = 0; i < n; i++) fresh += find_held(e->pending, filtered[i].key) == nullptr;
        if (e->pending->pending_count + fresh > SHADOW_BATCH_MAX) flush_pending_entry_locked(e);   // full: early, not lost
        if (e->pending->pending_count == 0) {
            const uint32_t left_ms = e->config.throttle_ms - (now_ms - e->throttle_last_ms);
            const TickType_t left  = pdMS_TO_TICKS(left_ms) + 1;   // a period of 0 asserts
            if (!e->debounce_timer)
                e->debounce_timer = xTimerCreate("dbounce", left, pdFALSE, static_cast<void*>(e), debounce_timer_cb);
            // Nothing starts the timer again for this window, so without it the next sweep sends what is held.
            if (!e->debounce_timer || xTimerChangePeriod(e->debounce_timer, left, 0) != pdPASS)
                e->debounce_pending_flush = true;
        } else if (now_ms - e->throttle_last_ms >= e->config.throttle_ms) {
            e->debounce_pending_flush = true;   // the timer's message is late or lost: the next sweep
        }
        shadow_pipeline_merge_pending(&e->config, e->pending, filtered, n);
    } else {
        upsert_cache(e, filtered, n);
        stage_attrs(e, filtered, n);
        mark_attrs_dirty(e);
    }
}

static void flush_pending_entry_locked(DeviceShadowEntry* e) {
    // Static — caller holds s_mutex, same reason as apply_pipeline_and_stage.
    // PSRAM for the same reason as the pipeline arrays above.
    EXT_RAM_BSS_ATTR static ZclAttribute out[SHADOW_BATCH_MAX];
    uint8_t n = e->pending ? shadow_pipeline_flush_pending(e->pending, out, SHADOW_BATCH_MAX) : 0;
    if (n > 0) {
        upsert_cache(e, out, n);
        stage_attrs(e, out, n);
        mark_attrs_dirty(e);
        e->throttle_last_ms = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);   // the next window counts from here
    }
    e->debounce_pending_flush = false;
}

// Before a change of debounce or throttle: what the old window holds goes out now (the caller publishes it), and its
// timer and buffer go, so the next report starts one of the new length. Caller holds s_emit_mutex and s_mutex.
static void close_window_locked(DeviceShadowEntry* e) {
    flush_pending_entry_locked(e);
    if (e->debounce_timer) {
        xTimerDelete(e->debounce_timer, 0);
        e->debounce_timer = nullptr;
    }
    heap_caps_free(e->pending);
    e->pending          = nullptr;
    e->throttle_last_ms = 0;
}

// ── task_shadow: debounce/occupancy housekeeping + deferred persistence ───

// Load the saved record of a held entry (nvs_hold) again, outside s_mutex like
// every NVS read. Still no memory: the next retry. Otherwise the saved keys the
// device has not reported since join the RAM ones, and from then on the entry
// is saved like any other (a record that turned out unreadable or gone joins
// nothing). Caller holds FlashOrder, so a remove's erase cannot cross it.
static void load_held(uint64_t ieee) {
    ShadowAttr* loaded = nullptr;
    uint16_t    n      = 0;
    if (nvs_load_attrs(ieee, &loaded, &n) == AttrLoad::NoMemory) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_entry(ieee);
    bool all = true;
    for (uint16_t i = 0; e && e->nvs_hold && i < n; i++) {
        if (zcl_attr_key_is_secret(loaded[i].key)) continue;
        // A cut key (drop_cut_key) whose whole key arrived during the hold: it retires here too.
        const bool cut = (loaded[i].flags & SHADOW_ATTR_MAYBE_CUT) &&
                         strnlen(loaded[i].key, ATTR_KEY_MAX) == SHADOW_V1_KEY_CUT;
        bool known = false;
        for (uint16_t j = 0; j < e->attr_count && !known; j++)
            known = strncmp(e->attrs[j].key, loaded[i].key, cut ? SHADOW_V1_KEY_CUT : ATTR_KEY_MAX) == 0;   // RAM is newer
        if (known) continue;
        ShadowAttr* sa = attr_slot_append(e);
        if (!sa) { all = false; break; }   // no memory again: hold on, merge the rest later
        *sa = loaded[i];
    }
    if (e && e->nvs_hold && all) {
        e->nvs_hold      = false;
        e->nvs_crc_valid = false;
        mark_attrs_dirty(e, true);   // the merged record goes to flash at the next sweep
        ESP_LOGI(TAG, "saved attrs of 0x%016llX loaded late (%u)", (unsigned long long)ieee, (unsigned)n);
    }
    xSemaphoreGive(s_mutex);
    heap_caps_free(loaded);
}

// Pre-fix (:446) the sweep held s_mutex across the FULL table doing
// sequential nvs_set_blob+commit per dirty entry — stalling the radio RX
// path, all readers and (via the old occupancy callback, :248) the FreeRTOS
// timer service task for the whole sweep. Now the locks are cycled per
// entry: lock → flush/serialize into a blob of its own (PSRAM, sized to fit) +
// clear flags → unlock → publish + flash write OUTSIDE the locks. Worst-case s_mutex hold
// is one entry's RAM work; flash latency never blocks the lock. The table is
// NOT append-only — device_shadow_remove() swap-with-last-compacts it — so a
// raw entry pointer must never be held across an unlock window: s_count and e
// are re-read under the lock each round (below), and the failed-write retry
// re-resolves the entry by ieee instead of reusing a stale pointer.
static void task_shadow(void* arg) {
    ShadowTaskMsg msg{};
    for (;;) {
        bool got_msg = (xQueueReceive(s_task_queue, &msg, pdMS_TO_TICKS(SWEEP_PERIOD_MS)) == pdTRUE);

        if (got_msg) {
            xSemaphoreTake(s_emit_mutex, portMAX_DELAY);
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            DeviceShadowEntry* e = find_entry(msg.ieee);
            if (e) {
                if (msg.kind == ShadowMsgKind::DebounceFlush) {
                    flush_pending_entry_locked(e);
                } else if (msg.kind == ShadowMsgKind::NoOccupancySince) {
                    no_occ_fire_locked(e);
                } else if (msg.kind == ShadowMsgKind::ResetTimeout) {
                    reset_apply_locked(e);
                } else {
                    occupancy_apply_locked(e);
                }
            }
            xSemaphoreGive(s_mutex);
            publish_staged();
            xSemaphoreGive(s_emit_mutex);
        }

        for (uint16_t i = 0; ; i++) {
            size_t   blob_len = 0;
            uint8_t* blob     = nullptr;
            uint64_t ieee     = 0;
            uint64_t retry    = 0;    // a held entry whose load is due again
            FlashOrder flash_order;   // from the copy below to its flash write (M5)

            xSemaphoreTake(s_emit_mutex, portMAX_DELAY);
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            if (i >= s_count) {
                xSemaphoreGive(s_mutex);
                xSemaphoreGive(s_emit_mutex);
                break;
            }
            DeviceShadowEntry* e = &s_shadow[i];
            if (e->debounce_pending_flush)    flush_pending_entry_locked(e);
            if (e->occupancy_timeout_pending) occupancy_apply_locked(e);
            if (e->no_occ_pending)            no_occ_fire_locked(e);
            if (e->reset_pending)         reset_apply_locked(e);

            uint32_t now_s = (uint32_t)(xTaskGetTickCount() / configTICK_RATE_HZ);
            // The keys on flash, only their values moved: the longer wait.
            const uint32_t wait_s = (e->nvs_crc_valid && e->attr_count == e->nvs_attr_count)
                                        ? NVS_VALUE_INTERVAL_S : NVS_MIN_INTERVAL_S;
            if (e->nvs_hold) {   // its record did not load: never written, its load retried
                if (now_s - e->nvs_last_write_s >= NVS_HOLD_RETRY_S) {
                    retry               = e->ieee;
                    e->nvs_last_write_s = now_s;
                }
            } else if (e->nvs_dirty &&
                (e->nvs_force || (now_s - e->nvs_last_write_s) >= wait_s)) {
                ieee = e->ieee;
                blob = attr_blob_build(e->attrs, e->attr_count, &blob_len);   // null: stays dirty, next sweep
                // Stamp + clear optimistically under the lock. An update
                // landing during the unlocked flash write below re-marks
                // dirty and persists on its next eligible sweep; a FAILED
                // write re-marks dirty after the stamp, giving a natural
                // NVS_MIN_INTERVAL_S backoff instead of hammering a failing
                // flash (and spamming ESP_LOGE) every SWEEP_PERIOD_MS.
                if (blob) {
                    e->nvs_dirty = false;
                    e->nvs_force = false;
                    if (persist_changed_locked(e, blob)) {
                        e->nvs_last_write_s = now_s;
                    } else {   // flash holds these bytes already
                        heap_caps_free(blob);
                        blob = nullptr;
                    }
                }
            }
            xSemaphoreGive(s_mutex);
            publish_staged();
            xSemaphoreGive(s_emit_mutex);

            if (retry) load_held(retry);
            const bool written = !blob || nvs_write_attr_blob(ieee, blob, blob_len);
            heap_caps_free(blob);
            if (!written) {
                // Re-resolve by ieee under the lock — do NOT reuse `e`. During the
                // unlocked flash write above, a concurrent device_shadow_remove()
                // swap-with-last-compacts the table (no longer append-only), so
                // &s_shadow[i] may now hold a different device or the wiped tail
                // slot. find_entry() re-marks the correct entry, or no-ops if this
                // device was removed mid-write (nothing left to persist).
                xSemaphoreTake(s_mutex, portMAX_DELAY);
                DeviceShadowEntry* re = find_entry(ieee);
                if (re) { re->nvs_dirty = true; re->nvs_crc_valid = false; }
                xSemaphoreGive(s_mutex);
            }
        }
    }
}

// ── Public API ────────────────────────────────────────────────────────────

void device_shadow_init() {
    // NVS format version guard. v6 = ATTR_KEY_MAX widened 20→28 +
    // ATTR_STR_MAX widened 32→48 so ShadowAttr grew 60 → 84 bytes
    // (SHA-F1 + SHA-F8 in docs/FINDINGS.md). v7 = F26: attr blob gained a
    // version+count+CRC header (ShadowBlobHdr), so the raw v6 layout no longer
    // validates — wipe it on first boot rather than rejecting per-device on load.
    // v8 = T27 (FINDINGS §9): the config 'c' blob gained its own version+CRC
    // header (CfgBlobHdr); the headerless v7 'c' blobs no longer match the
    // expected length, so wipe on first boot (configs re-seed from the SPA).
    // v9 = VAL_FLOAT: float attrs are now tagged VAL_FLOAT (not VAL_INT scaled
    // ×100). A pre-v9 cache holds float temperatures/humidities as VAL_INT, which
    // the type-driven JSON encoders no longer unscale (shown ×100, e.g. 2870),
    // and a same-value re-report won't refresh the tag — so wipe on upgrade and
    // let devices re-report as VAL_FLOAT.
    // v10 = z2m parity (2026-12-07): keys 48, texts 96, up to 255 keys a device;
    // attr blob v2 (variable records) and config blob v2. NOT a wipe: the v1
    // blobs of a v9 namespace still load (nvs_load_attrs / nvs_load_config) and
    // a device's next change rewrites them. The marker moves so a firmware from
    // before, which cannot read v2 blobs, does not discard them: it sees v10 as
    // newer (PB-01) and runs the shadow with NO persistence at all -- no attr
    // cache and no per-device config restored (the firmware's device options
    // re-apply debounce, throttle, occupancy and transition; filter lists are
    // not), nothing saved -- until this firmware is back. A device removed
    // meanwhile leaves its blobs behind.
    static constexpr uint8_t NVS_SHADOW_VERSION   = 10;
    static constexpr uint8_t NVS_SHADOW_KEPT_FROM = 9;   // the oldest format still read
    // Same partition as the device store (zhac_data on wired-core, WC-04).
    if (nvs_open_from_partition(zap_store_data_part(), NVS_NS, NVS_READWRITE, &s_nvs) == ESP_OK) {
        uint8_t ver = 0;
        const bool have_ver = nvs_get_u8(s_nvs, "ver", &ver) == ESP_OK;
        if (have_ver && ver > NVS_SHADOW_VERSION) {
            // Written by a newer firmware (this one is a downgrade): keep it
            // for that firmware and run from RAM (review 2026-10-24 PB-01).
            ESP_LOGE(TAG, "shadow NVS format v%u is newer than this firmware's v%u -- "
                          "not erased; the cache runs without persistence",
                     (unsigned)ver, (unsigned)NVS_SHADOW_VERSION);
            nvs_close(s_nvs);
            s_nvs = 0;
        } else if (have_ver && ver >= NVS_SHADOW_KEPT_FROM && ver < NVS_SHADOW_VERSION) {
            esp_err_t acc = ESP_OK;
            nvs_seq(&acc, nvs_set_u8(s_nvs, "ver", NVS_SHADOW_VERSION), TAG, "set_u8 ver");
            nvs_seq(&acc, nvs_commit(s_nvs), TAG, "commit ver");
            ESP_LOGI(TAG, "shadow NVS format v%u -> v%u, cache kept", (unsigned)ver, (unsigned)NVS_SHADOW_VERSION);
        } else if (!have_ver || ver != NVS_SHADOW_VERSION) {
            esp_err_t acc = ESP_OK;
            nvs_seq(&acc, nvs_erase_all(s_nvs), TAG, "erase_all shadow");
            if (acc == ESP_OK) {
                // Version marker only after a clean wipe — writing v7 over
                // a failed erase would park stale v6 blobs behind the new
                // marker (the F26 header check rejects them on load, but
                // the namespace must not claim an upgrade it didn't do).
                nvs_seq(&acc, nvs_set_u8(s_nvs, "ver", NVS_SHADOW_VERSION),
                        TAG, "set_u8 ver");
                nvs_seq(&acc, nvs_commit(s_nvs), TAG, "commit ver");
            }
            if (acc == ESP_OK)
                ESP_LOGW(TAG, "shadow NVS format upgraded v%d — cache cleared", NVS_SHADOW_VERSION);
            else
                ESP_LOGE(TAG, "shadow NVS upgrade incomplete — will retry next boot");
        }
    } else {
        // SHA-F12: surface the consequence — without persistence the
        // cache works in RAM only and resets every reboot. Existing
        // save_* paths gate on `s_nvs == 0` so operations stay safe.
        ESP_LOGE(TAG, "nvs_open shadow namespace failed — cache will run "
                       "without persistence (state lost on reboot)");
        s_nvs = 0;
    }

    s_mutex = xSemaphoreCreateMutex();
    configASSERT(s_mutex);
    s_emit_mutex = xSemaphoreCreateMutex();
    configASSERT(s_emit_mutex);
    s_flash_mutex = xSemaphoreCreateRecursiveMutex();
    configASSERT(s_flash_mutex);
    s_task_queue = zhac_queue_create(TASK_QUEUE_DEPTH, sizeof(ShadowTaskMsg));
    configASSERT(s_task_queue);

    s_shadow = static_cast<DeviceShadowEntry*>(
        heap_caps_calloc(ZAP_MAX_DEVICES, sizeof(DeviceShadowEntry), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    configASSERT(s_shadow);

    zhac_task_create_pinned(task_shadow, "task_shadow", zhac::stack::kDeviceShadow, nullptr, 4, nullptr, 1);
    ESP_LOGI(TAG, "device_shadow init OK");
}

uint16_t device_shadow_restore_from_pool(ZapDevice* pool, uint16_t count) {
    // Pre-fix (:500) this mutated s_shadow/s_count and loaded through the
    // shared s_attr_blob scratch with NO lock, racing task_shadow (spawned
    // earlier in init) which iterates the table every SWEEP_PERIOD_MS. Now each
    // device's NVS reads happen OUTSIDE s_mutex into a boot-only scratch
    // (leaf-lock rule), the table install goes under the lock, and the
    // DEVICE_JOIN publish runs after release.
    // Spawning task_shadow after restore instead was rejected: restore is
    // invoked by firmware after init() returns, so reordering would need a
    // split init/start API rippling through both firmware cores.
    // Boot-only scratch (PSRAM): restore is documented single-call/
    // single-task; ~800 B is too rich for the caller's stack. The attrs load
    // into an array of their own, which the entry then takes over.
    static EXT_RAM_BSS_ATTR DeviceConfig sc_cfg;

    uint16_t restored = 0;
    for (uint16_t i = 0; i < count; i++) {
        ZapDevice* d = &pool[i];

        bool has_cfg = nvs_load_config(d->ieee_addr, &sc_cfg);
        uint32_t cfg_crc = 0;
        if (has_cfg) {
            // F26: seed the dedupe CRC so an unchanged config re-push after
            // boot doesn't trigger a redundant NVS write.
            cfg_crc = esp_rom_crc32_le(0, reinterpret_cast<const uint8_t*>(&sc_cfg),
                                       sizeof(DeviceConfig));
        }
        ShadowAttr* loaded = nullptr;
        uint16_t ac = 0;
        const AttrLoad load = nvs_load_attrs(d->ieee_addr, &loaded, &ac);
        const bool has_attrs = load == AttrLoad::Loaded;

        uint32_t seen = 0;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        DeviceShadowEntry* e = find_or_create_entry(d->ieee_addr);
        if (!e) {
            xSemaphoreGive(s_mutex);
            heap_caps_free(loaded);
            continue;
        }
        if (has_cfg) {
            e->config        = sc_cfg;
            e->cfg_crc       = cfg_crc;
            e->cfg_crc_valid = true;
        }
        if (load == AttrLoad::NoMemory) {
            // Its keys stay on flash, untouched, until a later load takes them
            // (task_shadow: the first sweep, then every NVS_HOLD_RETRY_S).
            ESP_LOGE(TAG, "no memory for the saved attrs of 0x%016llX -- the record is kept, not written",
                     (unsigned long long)d->ieee_addr);
            e->nvs_hold         = true;
            e->nvs_last_write_s = (uint32_t)(xTaskGetTickCount() / configTICK_RATE_HZ) - NVS_HOLD_RETRY_S;
        }
        if (has_attrs && ac > 0) {
            uint16_t kept = 0;
            for (uint16_t j = 0; j < ac; j++)
                if (!zcl_attr_key_is_secret(loaded[j].key)) loaded[kept++] = loaded[j];
            heap_caps_free(e->attrs);
            e->attrs      = loaded;
            e->attr_cap   = ac;
            e->attr_count = kept;
            loaded        = nullptr;
            // Book what flash would hold, so a device that reports the values
            // it had writes nothing (PB-02) -- a v1 blob stays until a value
            // changes (out of memory: the next change writes it anyway).
            size_t blen = 0;
            if (uint8_t* blob = attr_blob_build(e->attrs, kept, &blen)) {
                (void)persist_changed_locked(e, blob);
                heap_caps_free(blob);
            }
            // A secret older firmware saved (ZR-06) is not restored, and the
            // next sweep writes the blob again without it.
            if (kept < ac) { e->nvs_crc_valid = false; mark_attrs_dirty(e); }
        }
        heap_caps_free(loaded);   // not taken (count 0)
        // The time of the device's last report, saved with its attrs.
        for (uint16_t j = 0; j < e->attr_count; j++) {
            if (strncmp(e->attrs[j].key, KEY_LAST_SEEN, ATTR_KEY_MAX) == 0) {
                seen = (uint32_t)e->attrs[j].int_val;
                break;
            }
        }
        xSemaphoreGive(s_mutex);

        // Onto the pool record itself (the caller holds the pool lock) when it
        // is newer. This used to go to zap_store_mark_dirty on a stack copy,
        // which keeps only the IEEE and later saves the LIVE record: the value
        // never arrived, and every record was rewritten 300 s after each boot.
        if (zap_clock_is_set(seen) && seen > d->last_seen) d->last_seen = seen;

        Event ev{};
        ev.type = EventType::DEVICE_JOIN;
        uint64_t ieee = d->ieee_addr;
        memcpy(ev.data, &ieee, sizeof(ieee));
        event_bus_publish(ev);
        restored++;
    }
    ESP_LOGI(TAG, "boot restore: %u devices", restored);
    return restored;
}

void device_shadow_flush_now() {
    if (!s_mutex) return;
    // Each entry's blob is its own (PSRAM, sized to fit), like the sweep's, and
    // its copy-and-write holds FlashOrder, so two writes of one device land in
    // the order they were copied, and never after a remove's erase (fix review
    // M5, N3).
    unsigned written = 0;
    for (uint16_t i = 0; ; i++) {
        uint64_t ieee = 0;
        size_t   len  = 0;
        uint8_t* blob = nullptr;
        FlashOrder flash_order;   // from the copy below to its flash write
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        if (i >= s_count) { xSemaphoreGive(s_mutex); break; }
        DeviceShadowEntry* e = &s_shadow[i];
        if (e->nvs_dirty && !e->nvs_hold && (blob = attr_blob_build(e->attrs, e->attr_count, &len))) {
            ieee = e->ieee;
            e->nvs_dirty = false;
            e->nvs_force = false;
            if (!persist_changed_locked(e, blob)) { heap_caps_free(blob); blob = nullptr; }   // already on flash
        }
        xSemaphoreGive(s_mutex);
        if (!blob) continue;
        const bool ok = nvs_write_attr_blob(ieee, blob, len);
        heap_caps_free(blob);
        if (ok) { written++; continue; }
        xSemaphoreTake(s_mutex, portMAX_DELAY);   // failed: the sweep retries it
        if (DeviceShadowEntry* re = find_entry(ieee)) { re->nvs_dirty = true; re->nvs_crc_valid = false; }
        xSemaphoreGive(s_mutex);
    }
    if (written) ESP_LOGI(TAG, "flush_now: %u device(s) written", written);
}

void device_shadow_persist_soon(uint64_t ieee) {
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    // As set_config does: the next sweep writes a dirty entry regardless of its wait.
    if (DeviceShadowEntry* e = find_entry(ieee); e && e->nvs_dirty) e->nvs_force = true;
    xSemaphoreGive(s_mutex);
}

void device_shadow_process(const ZapDevice* dev,
                           const ZclAttribute* attrs, uint8_t count)
{
    device_shadow_process_ieee(dev->ieee_addr, attrs, count);
}

void device_shadow_process_ieee(uint64_t ieee, const ZclAttribute* attrs, uint8_t count)
{
    _METRIC_TIMER_SCOPE(METRIC_SHADOW_PROCESS);
    // Radio RX path. Pre-fix (:412) this committed attr blobs to NVS while
    // holding s_mutex; persistence is now a dirty-mark handled by the
    // task_shadow sweep, and the bus publish happens after the lock drops.
    xSemaphoreTake(s_emit_mutex, portMAX_DELAY);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_or_create_entry(ieee);
    if (!e) {
        xSemaphoreGive(s_mutex);
        xSemaphoreGive(s_emit_mutex);
        return;
    }

    apply_pipeline_and_stage(e, attrs, count);

    // Inject synthetic _last_seen (bypasses pipeline — internal bookkeeping).
    // Only with a set clock: before SNTP the hub counts from 1970, and such a
    // value would overwrite a real one.
    const time_t now = time(nullptr);
    if (e->config.last_seen_enabled && zap_clock_is_set(now)) {
        ZclAttribute ls{};
        zcl_attr_set_int(&ls, KEY_LAST_SEEN, (int32_t)now, VAL_INT);
        ls.cluster = 0xFFFF;
        ls.attr_id = 0xFFFF;
        upsert_cache(e, &ls, 1);
    }

    xSemaphoreGive(s_mutex);
    publish_staged();
    xSemaphoreGive(s_emit_mutex);
}

void device_shadow_update_optimistic(uint64_t ieee, const char* key,
                                     uint8_t val_type, int32_t int_val)
{
    // A written secret (a lock PIN, an admin code) is never echoed as state: z2m publishes none for it, and the
    // event reaches MQTT, Home Assistant and every hub page (secret-keys review I2).
    if (!key || zcl_attr_key_is_secret(key)) return;
    // Update the cache AND publish a SHADOW_OPTIMISTIC event so the value
    // reaches the local webui + cloud. A no-report
    // device (Tuya LED driver) sends no attribute report after a command, so
    // without this the optimistic value stays trapped in the cache and the
    // cloud webUI never reflects the change. The event type is
    // SHADOW_OPTIMISTIC, not ZCL_ATTR, so the rule engine (ZCL_ATTR-only) never
    // fires on an unconfirmed value. Emit protocol (see the s_emit_mutex note
    // above): s_emit_mutex outermost, held across stage + publish; s_mutex is
    // released before publish_staged().
    xSemaphoreTake(s_emit_mutex, portMAX_DELAY);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_entry(ieee);
    bool staged = false;
    if (e) {
        ZclAttribute a{};
        zcl_attr_set_int(&a, key, int_val, static_cast<ValType>(val_type));
        upsert_cache(e, &a, 1);
        stage_attrs(e, &a, 1);
        staged = true;
    }
    xSemaphoreGive(s_mutex);
    if (staged) publish_staged(EventType::SHADOW_OPTIMISTIC);
    xSemaphoreGive(s_emit_mutex);
}

bool device_shadow_keep(uint64_t ieee, const ZclAttribute* a) {
    if (!a || !s_mutex) return false;
    if (zcl_attr_key_is_secret(a->key)) return true;   // done: a secret is never kept nor echoed (review I2)
    xSemaphoreTake(s_emit_mutex, portMAX_DELAY);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    // As a report (device_shadow_process_ieee): a device with no entry yet gets one; the value persists like a
    // reported one (C10 ruling: z2m keeps it in its saved state).
    DeviceShadowEntry* e = find_or_create_entry(ieee);
    bool staged = false;
    if (e) {
        drop_held(e, a->key, a);   // also when the cache has the value already
        bool same = false;
        for (uint16_t j = 0; j < e->attr_count; j++) {
            const ShadowAttr& c = e->attrs[j];
            if (strncmp(c.key, a->key, ATTR_KEY_MAX) != 0) continue;
            same = c.val_type == a->val_type &&
                   (a->val_type == VAL_STR ? strncmp(c.str_val, a->str_val, ATTR_STR_MAX) == 0 : c.int_val == a->int_val);
            break;
        }
        if (!same) {
            upsert_cache(e, a, 1);
            stage_attrs(e, a, 1);
            mark_attrs_dirty(e);
            staged = true;
        }
    } else if (a->val_type == VAL_STR && a->str_val[0] == kZclLongMark) {
        long_drop_locked(ieee, a->key);   // the table is full: the long text put for it is not kept after all
    }
    xSemaphoreGive(s_mutex);
    if (staged) publish_staged(EventType::ZCL_ATTR);
    xSemaphoreGive(s_emit_mutex);
    return e != nullptr;   // held: kept now, or already (C10 phase B fix round 1, M9: false = table full)
}

// The string twin of the above: same lock order (s_emit_mutex outermost, held
// across stage + publish; s_mutex released before publish_staged), same
// SHADOW_OPTIMISTIC emit, same find-only rule (an unknown device is a no-op).
// only_reported_text: store only over a key the device itself reported as
// text, or over no key at all when `create`.
static void optimistic_str(uint64_t ieee, const char* key, const char* str_val, bool only_reported_text,
                           bool create)
{
    if (!key || !str_val || zcl_attr_key_is_secret(key)) return;   // never echoed, as the number above
    ZclAttribute a{};
    zcl_attr_set_str(&a, key, "");
    // A long text (a schedule as JSON text) goes to the long-text table first, its marker into the slot.
    if (!device_shadow_text_put(ieee, key, str_val, strnlen(str_val, ZHAC_TEXT_MAX), a.str_val)) return;
    xSemaphoreTake(s_emit_mutex, portMAX_DELAY);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_entry(ieee);
    bool store = e != nullptr;
    if (e && only_reported_text) {
        store = create;
        for (uint16_t j = 0; j < e->attr_count; j++) {
            if (strncmp(e->attrs[j].key, key, ATTR_KEY_MAX) != 0) continue;
            store = e->attrs[j].val_type == VAL_STR;
            break;
        }
    }
    if (store) {
        upsert_cache(e, &a, 1);
        stage_attrs(e, &a, 1);
    } else if (a.str_val[0] == kZclLongMark) {
        long_drop_locked(ieee, key);   // put above for a value not kept after all
    }
    xSemaphoreGive(s_mutex);
    if (store) publish_staged(EventType::SHADOW_OPTIMISTIC);
    xSemaphoreGive(s_emit_mutex);
}

void device_shadow_update_optimistic_str(uint64_t ieee, const char* key, const char* str_val) {
    optimistic_str(ieee, key, str_val, false, true);
}

void device_shadow_update_optimistic_text(uint64_t ieee, const char* key, const char* value, bool create) {
    optimistic_str(ieee, key, value, true, create);
}

uint8_t device_shadow_get_attrs(uint64_t ieee, ShadowAttr* out, uint8_t max_count) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_entry(ieee);
    if (!e) { xSemaphoreGive(s_mutex); return 0; }
    const uint8_t n = (e->attr_count < max_count) ? (uint8_t)e->attr_count : max_count;
    for (uint8_t i = 0; i < n; i++) out[i] = e->attrs[i];
    xSemaphoreGive(s_mutex);
    return n;
}

ShadowAttr* device_shadow_copy_attrs(uint64_t ieee, uint16_t* count) {
    *count = 0;
    if (!s_mutex) return nullptr;
    ShadowAttr* out = nullptr;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (const DeviceShadowEntry* e = find_entry(ieee); e && e->attr_count) {
        // Under the lock, so the size is the one copied (the heap's lock is a leaf).
        const size_t bytes = (size_t)e->attr_count * sizeof(ShadowAttr);
        out = static_cast<ShadowAttr*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (out) {
            memcpy(out, e->attrs, bytes);
            *count = e->attr_count;
        }
    }
    xSemaphoreGive(s_mutex);
    return out;
}

// P2-T18 def 7 (FINDINGS §7): single-attr read by key. LEAF lock only (T10):
// take s_mutex, find_entry, linear key scan, copy out, release. No NVS, no
// publish, no nested lock — so it is safe on the event-drain task and lets
// the ZIGBEE_TOGGLE action avoid a ~2.7 KB ShadowAttr[32] + 522 B device
// snapshot on that shared stack.
bool device_shadow_get_attr(uint64_t ieee, const char* key, ShadowAttr* out) {
    // Null-safe like zigbee_pool_lock(): the P4 main-core starts simple_rules,
    // which seeds its rule memory from here, before device_shadow_init(). No
    // table yet means no attribute, and taking a NULL mutex would assert.
    if (!key || !out || !s_mutex) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_entry(ieee);
    bool found = false;
    if (e) {
        for (uint16_t i = 0; i < e->attr_count; i++) {
            if (strncmp(e->attrs[i].key, key, ATTR_KEY_MAX) == 0) {
                *out = e->attrs[i];
                found = true;
                break;
            }
        }
    }
    xSemaphoreGive(s_mutex);
    return found;
}

bool device_shadow_visit_attrs(uint64_t ieee, void (*fn)(const ShadowAttr& a, void* ctx), void* ctx) {
    if (!fn || !s_mutex) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const DeviceShadowEntry* e = find_entry(ieee);
    for (uint16_t i = 0; e && i < e->attr_count; i++) fn(e->attrs[i], ctx);
    xSemaphoreGive(s_mutex);
    return e != nullptr;
}

bool device_shadow_set_config(uint64_t ieee, const DeviceConfig* cfg) {
    FlashOrder flash_order;   // its flash write or erase, in order with the sweep's (M5)
    CfgPersist cp;
    xSemaphoreTake(s_emit_mutex, portMAX_DELAY);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_or_create_entry(ieee);
    if (!e) {
        xSemaphoreGive(s_mutex);
        xSemaphoreGive(s_emit_mutex);
        return false;
    }

    close_window_locked(e);
    // Pre-fix this force-persisted flushed attrs synchronously (under the
    // lock). Same intent, leaf-lock safe: the force flag makes the next
    // sweep (≤ SWEEP_PERIOD_MS) write regardless of NVS_MIN_INTERVAL_S.
    if (e->nvs_dirty) e->nvs_force = true;

    e->config = *cfg;
    cfg_clamp_counts(&e->config);   // T27: caller-supplied counts may exceed
                                    // DEVICE_CONFIG_FILTER_MAX (REST/SPA bug,
                                    // fuzzing) — clamp before it reaches the
                                    // pipeline arrays or gets persisted.
    persist_config_prepare_locked(e, &cp);
    xSemaphoreGive(s_mutex);
    publish_staged();
    xSemaphoreGive(s_emit_mutex);

    persist_config_commit(&cp);
    return true;
}

bool device_shadow_set_throttle_ms(uint64_t ieee, uint32_t throttle_ms) {
    FlashOrder flash_order;   // its flash write or erase, in order with the sweep's (M5)
    CfgPersist cp;
    xSemaphoreTake(s_emit_mutex, portMAX_DELAY);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_or_create_entry(ieee);
    if (!e) {
        xSemaphoreGive(s_mutex);
        xSemaphoreGive(s_emit_mutex);
        return false;
    }
    close_window_locked(e);
    e->config.throttle_ms = throttle_ms;
    persist_config_prepare_locked(e, &cp);
    xSemaphoreGive(s_mutex);
    publish_staged();
    xSemaphoreGive(s_emit_mutex);

    persist_config_commit(&cp);
    return true;
}

bool device_shadow_get_config(uint64_t ieee, DeviceConfig* out) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_entry(ieee);
    if (!e) { xSemaphoreGive(s_mutex); return false; }
    *out = e->config;
    xSemaphoreGive(s_mutex);
    return true;
}

void device_shadow_clear_attrs(uint64_t ieee) {
    FlashOrder flash_order;   // its flash write or erase, in order with the sweep's (M5)
    bool found = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_entry(ieee);
    if (e) {
        found = true;
        entry_free_bufs(e);   // the attr slots and the debounce buffer

        // 0-tick timer posts — non-blocking, allowed under the leaf lock.
        if (e->occupancy_timer) { xTimerDelete(e->occupancy_timer, 0); e->occupancy_timer = nullptr; }
        if (e->debounce_timer)  { xTimerDelete(e->debounce_timer, 0);  e->debounce_timer  = nullptr; }
        if (e->no_occ_timer)    { xTimerDelete(e->no_occ_timer, 0);    e->no_occ_timer    = nullptr; }
        if (e->reset_timer) { xTimerDelete(e->reset_timer, 0); e->reset_timer = nullptr; }

        e->throttle_last_ms = 0;
        e->debounce_pending_flush = false;
        e->occupancy_timeout_pending = false;
        e->no_occ_pending = false;
        e->reset_pending = false;
        e->no_occ = NoOccupancySince{ e->no_occ.interval_s, false, false, false };  // keep the option
        e->nvs_dirty = false;
        e->nvs_force = false;
        e->nvs_crc_valid = false;   // the blob is erased below
        e->nvs_hold = false;        // so there is no saved record left to protect
        e->attr_overflow_logged = false;  // T27: cache emptied — re-arm the
                                          // once-per-device overflow log so a
                                          // refill that overflows again is seen
    }
    xSemaphoreGive(s_mutex);

    // Leaf-lock rule: the NVS erase moved outside s_mutex. Worst-case
    // interleave: the sweep serialized this entry just before the clear and
    // its unlocked flash write lands AFTER the erase, resurrecting the
    // pre-clear blob until the device's next persisted update (rejoin
    // traffic re-marks dirty, so ≤ NVS_MIN_INTERVAL_S). Millisecond-wide
    // window, RAM state stays correct, and only a reboot inside it would
    // ever load the stale blob — accepted over flash I/O under the lock.
    bool nvs_ok = true;
    if (found && s_nvs) {
        char key[16];
        shadow_key(key, 'a', ieee);   // Q76: full 64-bit IEEE, base36
        esp_err_t e = nvs_erase_key(s_nvs, key);
        if (e != ESP_ERR_NVS_NOT_FOUND) {  // never persisted → nothing to do
            // nullptr acc: nvs_seq still logs each failing op; the two
            // results gate the summary line below. `&=` keeps the commit
            // attempted even after a failed erase (no short-circuit).
            nvs_ok = nvs_seq(nullptr, e, TAG, "erase_key attr clear") == ESP_OK;
            nvs_ok &= nvs_seq(nullptr, nvs_commit(s_nvs), TAG,
                              "commit attr clear") == ESP_OK;
        }
    }
    if (nvs_ok) {
        ESP_LOGI(TAG, "Cleared shadow attr cache ieee=0x%016llX",
                 (unsigned long long)ieee);
    } else {
        ESP_LOGW(TAG, "Shadow attr cache ieee=0x%016llX: RAM cleared; NVS erase "
                      "failed — cached attrs may resurface on reboot",
                 (unsigned long long)ieee);
    }
}

bool device_shadow_remove_attr(uint64_t ieee, const char* key) {
    if (!key) return false;
    bool removed = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (DeviceShadowEntry* e = find_entry(ieee)) {
        drop_held(e, key, nullptr);
        for (uint16_t j = 0; j < e->attr_count; j++) {
            if (strncmp(e->attrs[j].key, key, ATTR_KEY_MAX) != 0) continue;
            // Shift the tail down so the remaining attrs keep their order.
            memmove(&e->attrs[j], &e->attrs[j + 1],
                    (size_t)(e->attr_count - j - 1) * sizeof(e->attrs[0]));
            e->attr_count--;
            memset(&e->attrs[e->attr_count], 0, sizeof(e->attrs[0]));
            mark_attrs_dirty(e);
            removed = true;
            break;
        }
    }
    long_drop_locked(ieee, key);
    xSemaphoreGive(s_mutex);
    if (removed) {
        ESP_LOGI(TAG, "Dropped stale attr '%s' ieee=0x%016llX", key, (unsigned long long)ieee);
        Event ev{};
        ev.type = EventType::ATTR_REMOVED;
        auto& z = *reinterpret_cast<ZclAttrEvent*>(ev.data);
        z.ieee = ieee;
        strlcpy(z.key, key, sizeof(z.key));
        event_bus_publish(ev);
    }
    return removed;
}

// T27 (FINDINGS §9, SHA-F3): reclaim a departed device's table slot + timers +
// BOTH NVS keys. See the header for the contract; in short, this is the
// "forget forever" teardown, distinct from clear_attrs (which keeps the slot
// for a rejoin). Lock model (T10): all table/timer work under the leaf
// s_mutex; the two NVS erases run AFTER the lock is released.
void device_shadow_remove(uint64_t ieee) {
    FlashOrder flash_order;   // its flash write or erase, in order with the sweep's (M5)
    bool found = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_entry(ieee);
    if (e) {
        found = true;

        // Delete this entry's timers FIRST (0-tick posts — non-blocking,
        // allowed under the leaf lock; same as clear_attrs). Null them so a
        // stale callback can't reference the about-to-be-vacated slot.
        if (e->occupancy_timer) { xTimerDelete(e->occupancy_timer, 0); e->occupancy_timer = nullptr; }
        if (e->debounce_timer)  { xTimerDelete(e->debounce_timer, 0);  e->debounce_timer  = nullptr; }
        if (e->no_occ_timer)    { xTimerDelete(e->no_occ_timer, 0);    e->no_occ_timer    = nullptr; }
        if (e->reset_timer) { xTimerDelete(e->reset_timer, 0); e->reset_timer = nullptr; }
        entry_free_bufs(e);   // before the swap moves another entry's buffers into this slot

        // Reclaim the slot via swap-with-last (same O(1) pattern as the
        // zigbee pool's pool_remove). find_or_create_entry only ever appends
        // at s_count, so a plain tombstone would NOT free the slot — the table
        // would still grow unbounded on device churn. Swap genuinely shrinks
        // s_count.
        uint16_t idx  = (uint16_t)(e - s_shadow);
        uint16_t last = (uint16_t)(s_count - 1);
        if (idx != last) {
            s_shadow[idx] = s_shadow[last];   // move the last entry into the hole
            // The moved entry's software timers were created with their OLD
            // address as the FreeRTOS timer ID (pvTimerGetTimerID → entry*).
            // After relocation that ID dangles, so re-point any live timer to
            // the entry's NEW address. Timer callbacks only enqueue by ieee
            // (re-resolved under s_mutex in task_shadow), so a callback that
            // races this fixup still finds the correct entry by IEEE.
            DeviceShadowEntry* moved = &s_shadow[idx];
            if (moved->debounce_timer)  vTimerSetTimerID(moved->debounce_timer,  static_cast<void*>(moved));
            if (moved->occupancy_timer) vTimerSetTimerID(moved->occupancy_timer, static_cast<void*>(moved));
            if (moved->no_occ_timer)    vTimerSetTimerID(moved->no_occ_timer,    static_cast<void*>(moved));
            if (moved->reset_timer) vTimerSetTimerID(moved->reset_timer, static_cast<void*>(moved));
        }
        memset(&s_shadow[last], 0, sizeof(DeviceShadowEntry));  // wipe the vacated tail slot
        s_count--;
    }
    xSemaphoreGive(s_mutex);

    if (!found) return;   // unknown ieee — nothing in RAM or (by construction) NVS

    // Leaf-lock rule: NVS erase outside s_mutex. A sweep or config write that
    // copied this entry before the slot went has finished: FlashOrder, taken
    // first, orders it before this erase (M5). An in-flight one for the moved
    // entry targets a different key. Erase BOTH the 'a' (attr) and 'c' (config) keys —
    // clear_attrs only ever erased 'a', so removed devices leaked their 'c'
    // config blob in NVS forever.
    if (s_nvs) {
        char ka[16], kc[16];
        shadow_key(ka, 'a', ieee);
        shadow_key(kc, 'c', ieee);
        esp_err_t ea = nvs_erase_key(s_nvs, ka);
        if (ea == ESP_ERR_NVS_NOT_FOUND) ea = ESP_OK;   // never persisted → fine
        esp_err_t ec = nvs_erase_key(s_nvs, kc);
        if (ec == ESP_ERR_NVS_NOT_FOUND) ec = ESP_OK;
        nvs_seq(nullptr, ea, TAG, "erase_key attr remove");
        nvs_seq(nullptr, ec, TAG, "erase_key config remove");
        nvs_seq(nullptr, nvs_commit(s_nvs), TAG, "commit remove");
    }
    ESP_LOGI(TAG, "Removed shadow entry ieee=0x%016llX (slot+timers+NVS reclaimed)",
             (unsigned long long)ieee);
}

bool device_shadow_set_debounce_ms(uint64_t ieee, uint32_t debounce_ms) {
    FlashOrder flash_order;   // its flash write or erase, in order with the sweep's (M5)
    CfgPersist cp;
    xSemaphoreTake(s_emit_mutex, portMAX_DELAY);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_or_create_entry(ieee);
    if (!e) {
        xSemaphoreGive(s_mutex);
        xSemaphoreGive(s_emit_mutex);
        return false;
    }

    close_window_locked(e);
    e->config.debounce_ms = debounce_ms;
    persist_config_prepare_locked(e, &cp);
    xSemaphoreGive(s_mutex);
    publish_staged();
    xSemaphoreGive(s_emit_mutex);

    persist_config_commit(&cp);
    return true;
}

bool device_shadow_set_occupancy_timeout(uint64_t ieee, uint16_t timeout_s) {
    FlashOrder flash_order;   // its flash write or erase, in order with the sweep's (M5)
    CfgPersist cp;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_entry(ieee);
    if (!e) { xSemaphoreGive(s_mutex); return false; }

    e->config.occupancy_timeout_s   = timeout_s;
    e->config.occupancy_timeout_set = 1;   // the user's choice: the default no longer applies

    if (timeout_s == 0 && e->occupancy_timer) {
        xTimerDelete(e->occupancy_timer, 0);
        e->occupancy_timer = nullptr;
    }

    persist_config_prepare_locked(e, &cp);
    xSemaphoreGive(s_mutex);
    persist_config_commit(&cp);
    return true;
}

bool device_shadow_set_occupancy_default(uint64_t ieee, uint16_t timeout_s) {
    if (!s_mutex) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_or_create_entry(ieee);
    if (e) e->occupancy_default_s = timeout_s;
    xSemaphoreGive(s_mutex);
    return e != nullptr;
}

bool device_shadow_set_reset_default(uint64_t ieee, const char* key, uint16_t timeout_s) {
    const char* k = key && strcmp(key, KEY_VIBRATION) == 0 ? KEY_VIBRATION
                  : key && strcmp(key, KEY_RUNNING) == 0   ? KEY_RUNNING
                                                           : nullptr;
    if (!s_mutex || !k) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_or_create_entry(ieee);
    if (e) {
        e->reset_default_s = timeout_s;
        e->reset_key = k;
    }
    xSemaphoreGive(s_mutex);
    return e != nullptr;
}

uint16_t device_shadow_get_reset_timeout(uint64_t ieee, const char* key) {
    if (!s_mutex || !key) return 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const DeviceShadowEntry* e = find_entry(ieee);
    const uint16_t s = e && strcmp(e->reset_key ? e->reset_key : KEY_VIBRATION, key) == 0 ? e->reset_default_s : 0;
    xSemaphoreGive(s_mutex);
    return s;
}

bool device_shadow_set_vibration_default(uint64_t ieee, uint16_t timeout_s) {
    return device_shadow_set_reset_default(ieee, KEY_VIBRATION, timeout_s);
}

uint16_t device_shadow_get_vibration_timeout(uint64_t ieee) {
    return device_shadow_get_reset_timeout(ieee, KEY_VIBRATION);
}

uint16_t device_shadow_get_occupancy_timeout(uint64_t ieee) {
    if (!s_mutex) return 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const DeviceShadowEntry* e = find_entry(ieee);
    const uint16_t s = e ? occupancy_interval(e) : 0;
    xSemaphoreGive(s_mutex);
    return s;
}

bool device_shadow_set_no_occupancy_since(uint64_t ieee, uint16_t seconds) {
    if (!s_mutex) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_or_create_entry(ieee);
    if (e) {
        const NoOccupancySince::Step s = e->no_occ.set_interval(seconds);
        if (s.disarm && e->no_occ_timer) xTimerStop(e->no_occ_timer, 0);   // never publishes
    }
    xSemaphoreGive(s_mutex);
    return e != nullptr;
}

uint16_t device_shadow_get_no_occupancy_since(uint64_t ieee) {
    if (!s_mutex) return 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const DeviceShadowEntry* e = find_entry(ieee);
    const uint16_t s = e ? e->no_occ.interval_s : 0;
    xSemaphoreGive(s_mutex);
    return s;
}

void device_shadow_resume_timers(uint64_t ieee) {
    if (!s_mutex) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (DeviceShadowEntry* e = find_entry(ieee)) {
        const char* const rkey = e->reset_key ? e->reset_key : KEY_VIBRATION;
        bool occ_known = false, occupied = false, resetting = false, published = false;
        for (uint16_t j = 0; j < e->attr_count; j++) {
            const ShadowAttr& a = e->attrs[j];
            if (a.val_type == VAL_STR) continue;
            if (zcl_attr_key_channel(a.key, KEY_OCCUPANCY) >= 0) { occ_known = true; occupied = occupied || a.int_val != 0; }
            else if (strncmp(a.key, rkey, ATTR_KEY_MAX) == 0) resetting = a.int_val == 1;
            else if (strncmp(a.key, KEY_NO_OCC_SINCE, ATTR_KEY_MAX) == 0) published = a.int_val != 0;
        }
        if (const uint16_t s = occupancy_interval(e); s > 0 && occupied)
            arm_reset(&e->occupancy_timer, "occ_ttl", e, s, occupancy_timeout_cb);
        if (e->reset_default_s > 0 && resetting)
            arm_reset(&e->reset_timer, "reset_ttl", e, e->reset_default_s, reset_timer_cb);
        if (occ_known) no_occ_do_locked(e, e->no_occ.resume(occupied, published));
    }
    xSemaphoreGive(s_mutex);
}

bool device_shadow_set_transition_ds(uint64_t ieee, uint16_t ds) {
    if (!s_mutex) return false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    DeviceShadowEntry* e = find_or_create_entry(ieee);
    if (e) e->transition_ds = ds;
    xSemaphoreGive(s_mutex);
    return e != nullptr;
}

uint16_t device_shadow_get_transition_ds(uint64_t ieee) {
    if (!s_mutex) return 0xFFFF;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const DeviceShadowEntry* e = find_entry(ieee);
    const uint16_t ds = e ? e->transition_ds : 0xFFFF;
    xSemaphoreGive(s_mutex);
    return ds;
}
