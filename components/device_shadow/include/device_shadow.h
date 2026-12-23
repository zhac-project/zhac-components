// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include "zap_common.h"
#include "zcl_attribute.h"
#include "no_occupancy_since.h"
#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include <cstddef>
#include <cstdint>
#include <stdbool.h>

// Concurrency: event-bus FILTERS must not call shadow APIs that emit ZCL_ATTR
// (process / config setters) — filters run in the publisher's task and
// self-deadlock on the shadow's outer emit lock; drain-side HANDLERS are fine.

// ── ShadowAttr — one cached attribute slot (152 bytes, string-keyed) ─────
// A RAM record only: flash keeps variable-length records (device_shadow.cpp,
// attr blob v2), so its size is free to follow ATTR_KEY_MAX / ATTR_STR_MAX
// (48 / 96 since the z2m-parity widening; 28 / 48 before, 84 bytes).
struct __attribute__((packed)) ShadowAttr {
    char     key[ATTR_KEY_MAX];   // 0-47    null-terminated attribute name
    uint8_t  val_type;            // 48      ValType
    uint8_t  flags;               // 49      bit 0: maybe cut (a 27-character key from the old firmware's
                                  //         record, device_shadow.cpp); other bits 0
    uint16_t _pad;                // 50-51
    union {
        int32_t int_val;                // 52-55  when val_type==VAL_INT/BOOL
        char    str_val[ATTR_STR_MAX];  // 52-147 when val_type==VAL_STR
    };
    uint32_t ts;                  // 148-151 seconds since boot; 0 = never seen
};
static_assert(sizeof(ShadowAttr) == 152);
static_assert(offsetof(ShadowAttr, val_type) == ATTR_KEY_MAX);
static_assert(offsetof(ShadowAttr, int_val)  == 52);
static_assert(offsetof(ShadowAttr, ts)       == 148);

// Distinct keys one device can hold. The slots grow on demand, 16 at a time,
// in PSRAM (DeviceShadowEntry::attrs), so a device with a dozen keys pays for
// 16, not for the cap. z2m's largest definition (Danfoss Icon2) exposes 276
// keys; 320 leaves room (W6-T2; 255 before). A device of more than 255 keys
// pays 152 B a key in PSRAM (320: 48.6 KB) and writes a v3 record.
static constexpr uint16_t DEVICE_SHADOW_ATTR_MAX = 320;

// ── DeviceConfig — per-device middleware configuration ────────────────────
// Filter arrays are now string-keyed too. Each slot stores a short attribute
// name (e.g. "linkquality"). Persisted in NVS under the shadow schema.
static constexpr uint8_t DEVICE_CONFIG_FILTER_MAX = 8;

struct __attribute__((packed)) DeviceConfig {
    uint32_t debounce_ms;              // 0 = disabled
    uint32_t throttle_ms;              // 0 = disabled
    bool     last_seen_enabled;        // update ZapDevice.last_seen on each message
    bool     optimistic;               // update cache on successful command send
    uint8_t  filtered_count;           // number of entries in filtered[]
    uint8_t  debounce_ignore_count;    // number of entries in debounce_ignore[]
    char     filtered[DEVICE_CONFIG_FILTER_MAX][ATTR_KEY_MAX];
    char     debounce_ignore[DEVICE_CONFIG_FILTER_MAX][ATTR_KEY_MAX];
    uint16_t occupancy_timeout_s;      // "no motion" interval chosen by the user, 0 = never
    // 1 = occupancy_timeout_s was chosen by the user; 0 = not chosen, so the
    // device definition's default applies (device_shadow_set_occupancy_default).
    // Was padding: configs saved before it read 0, and a nonzero interval in
    // them could only have come from the user, so it still counts as chosen.
    uint8_t  occupancy_timeout_set;
    uint8_t  _cfg_pad;                 // alignment padding
};

// ── Runtime-only pending state for debounce and throttle (not persisted) ─
// Distinct keys one window holds. A new key past them: debounce drops it, throttle sends what it holds and goes on.
struct PendingState {
    ZclAttribute pending[32];
    uint8_t      pending_count;
};

// ── Runtime shadow entry (PSRAM, partially persisted) ────────────────────
struct DeviceShadowEntry {
    uint64_t      ieee;
    ShadowAttr*   attrs;            // last-known state cache (persisted in NVS); PSRAM,
                                    // attr_cap slots, null until the first key
    uint16_t      attr_cap;
    uint16_t      attr_count;
    DeviceConfig  config;           // persisted in NVS
    TimerHandle_t debounce_timer;   // runtime-only: the end of a debounce or throttle window
    TimerHandle_t occupancy_timer;  // runtime-only, occupancy TTL
    PendingState* pending;          // runtime-only, PSRAM; null until debounce or throttle first needs it
    uint32_t      throttle_last_ms; // runtime-only, milliseconds
    uint32_t      nvs_last_write_s; // runtime-only, seconds since boot
    volatile bool debounce_pending_flush; // set by timer cb if queue full (fallback)
    volatile bool occupancy_timeout_pending; // set by timer cb if queue full (fallback)
    bool          nvs_dirty;        // runtime-only — skipped NVS write pending flush
    bool          nvs_force;        // runtime-only — next sweep writes regardless of interval
    uint32_t      cfg_crc;          // F26: crc32 of last-persisted config (dedupe writes)
    bool          cfg_crc_valid;    // F26: true once cfg_crc reflects a persisted config
    uint32_t      nvs_crc;          // runtime-only: crc32 of the attr blob on flash (PB-02 dedupe)
    bool          nvs_crc_valid;    // runtime-only: nvs_crc is what flash holds
    uint16_t      nvs_attr_count;   // runtime-only: attr_count when that blob was written
    bool          nvs_hold;         // runtime-only: the saved record did not load (no PSRAM at boot), so it is
                                    // never written until a later load (task_shadow retries) merges it
    bool          attr_overflow_logged; // T27: once-per-device log gate for the
                                        // DEVICE_SHADOW_ATTR_MAX cap (avoids per-frame spam)
    uint16_t      occupancy_default_s;  // runtime-only: the definition's "no motion"
                                        // default (device_shadow_set_occupancy_default)
    // runtime-only: "no motion since" (device_shadow_set_no_occupancy_since).
    // The interval is the caller's to persist; the firmware's device options
    // store re-applies it at boot.
    NoOccupancySince no_occ;
    TimerHandle_t    no_occ_timer;
    volatile bool    no_occ_pending;    // set by timer cb if queue full (fallback)
    // runtime-only: a key's reset to false (z2m option vibration_timeout; legacy.fz.tuya_cover's running, W6-H4), the
    // definition's interval (device_shadow_set_reset_default). One per device: `reset_key` (vibration or running).
    TimerHandle_t    reset_timer;
    volatile bool    reset_pending;     // set by timer cb if queue full (fallback)
    uint16_t         reset_default_s;
    const char*      reset_key;         // a static text; null = vibration
    // runtime-only: the light's default transition in tenths of a second
    // (device_shadow_set_transition_ds); 0xFFFF = none. The firmware's device
    // options store keeps it and re-applies it at boot.
    uint16_t         transition_ds;
};

// ── Public API ────────────────────────────────────────────────────────────

// Lifecycle — init only (mutex, queues, NVS version guard, shadow alloc,
// task spawn). Does NOT load device entries. Call after zap_store_init().
// Pair with device_shadow_restore_from_pool() once the device pool has
// been populated (e.g. via zigbee_pool_restore_persisted()) to seed the
// per-device shadow entries from the persisted NVS attr cache.
void device_shadow_init();

// Restore shadow entries (config + attrs + last_seen) for each device
// in the supplied pool slice. Caller must hold the pool lock for the
// duration of the call (the pool array is iterated in place). A device's
// last_seen is raised in place to a `_last_seen` (the time of its last
// report) when that is newer and was taken with a set clock; blobs written
// since review PB-02 no longer carry it (the device store keeps last_seen).
// Table mutation is serialised internally against the (already-running)
// task_shadow housekeeping loop; NVS reads and the DEVICE_JOIN event
// fired per restored device both happen outside the shadow lock.
// Boot-path only: must not run concurrently with itself. Returns the
// number of entries restored.
uint16_t device_shadow_restore_from_pool(ZapDevice* pool, uint16_t count);

// Write every device's unsaved attrs now, without the wait the sweep keeps
// (5 min after a new key, 30 min when only values changed). For the shutdown
// handler and OTA: a graceful restart otherwise drops those changes. A blob
// identical to the one on flash is not written. Blocks on flash writes; task
// context only.
void device_shadow_flush_now();

// Write this device's unsaved attrs at the next sweep (within SWEEP_PERIOD_MS),
// without the wait above: for a value a restart must find as it is, such as a
// door contact or a leak the alarm panel takes as its last known value. The
// flag set_config uses (nvs_force); nothing unsaved or an unknown device: no-op.
// Takes the shadow lock briefly; never waits on flash.
void device_shadow_persist_soon(uint64_t ieee);

// Called by zigbee_mgr / zhc_adapter_shadow_bridge to register a decoded
// attribute against a device.
void device_shadow_process(const ZapDevice* dev,
                           const ZclAttribute* attrs, uint8_t count);
// The same by IEEE, the only thing of the device it reads: the decode path
// runs on the radio task's stack and passes no ZapDevice copy (review ZR-04).
void device_shadow_process_ieee(uint64_t ieee, const ZclAttribute* attrs, uint8_t count);

// Called after a successful command send when config.optimistic==true.
void device_shadow_update_optimistic(uint64_t ieee, const char* key,
                                     uint8_t val_type, int32_t int_val);

// A state-only write (the converter kept the value, nothing went on air; C10 fix
// rounds 1-2): final, not optimistic. Stored and published as ZCL_ATTR (rules and
// Lua see it) with a->hop, the rule hops behind it, past the pipeline's filter,
// throttle and debounce (nothing will report it again). Nothing at all when the
// shadow already holds that value, so a rule that writes what triggered it stops
// there. Like a report it persists (the entry is marked dirty) and a device with no
// entry yet gets one. True when the shadow holds the value (kept now or already);
// false only when the table is full (C10 phase B fix round 1).
bool device_shadow_keep(uint64_t ieee, const ZclAttribute* a);

// The string twin of device_shadow_update_optimistic (a colour "#rrggbb", a
// colour mode): stores VAL_STR and emits SHADOW_OPTIMISTIC. The caller
// validates the text (the push path does not re-check UTF-8).
void device_shadow_update_optimistic_str(uint64_t ieee, const char* key, const char* str_val);
// The same for a text value (an enum such as keep_time "60"), but only over a
// key the device already reported as text: the text a UI sends ("ON",
// "toggle") is not always the form the device reports, so anything else
// waits for the device's own report. `create`: the key may also be new, for a
// setting the definition exposes as state that the device never reports (a
// Tuya light's color_power_on_behavior); a non-text value is still left alone.
void device_shadow_update_optimistic_text(uint64_t ieee, const char* key, const char* value, bool create);

// ── Long texts (round 2026-12-07 C10) ───────────────────────────────────
// A text value of ATTR_STR_MAX bytes or more, up to ZHAC_TEXT_MAX - 1, lives in
// a table beside the slots (PSRAM, made at the first one: kLongTexts entries,
// each text in a PSRAM block sized to it, so at most kLongTexts KB). Its slot
// holds a marker (zcl_attribute.h kZclLongMark + the text's hash), so a changed
// text is a changed value to the pipeline and an unchanged one is not. A marker
// is never written to flash: a long text is RAM only, gone at a restart until the
// device reports it again. Full table: the text put longest ago gives way (its
// key then shows nothing until reported again). A device's texts go with
// device_shadow_remove / clear_attrs, a key's with remove_attr.
static constexpr uint8_t kLongTexts = 64;

// The value to store for `text` (len bytes, no NUL needed) in a slot's str_val
// (`slot`, ATTR_STR_MAX bytes): the text itself when it fits (and the key's long
// text, if any, is dropped), else its marker with the text kept in the table.
// False when len >= ZHAC_TEXT_MAX or the table cannot be had (no memory): the
// caller keeps nothing. Takes the shadow's leaf lock; allocates; no flash.
// `json`: the text is JSON (an object or array the decoder marked, kZclJsonMark):
// kept in the table whatever its length, and readers get ShadowText::json.
bool device_shadow_text_put(uint64_t ieee, const char* key, const char* text, size_t len, char* slot,
                            bool json = false);

// A VAL_STR value as readers show it (WS, REST, MQTT, Home Assistant, Lua's
// get_attr, a converter's kept state): `s` is the text, NUL-terminated, valid
// while the ShadowText lives. False for a marker whose text is gone (a restart,
// the table full): leave the key out.
struct ShadowText {
    const char* s = nullptr;
    size_t      len = 0;
    bool        json = false;               // JSON text: publish it as JSON (WS / MQTT), not as a string
    char*       owned = nullptr;            // a long text's PSRAM copy
    char        small[ATTR_STR_MAX + 1] = {};
    ShadowText() = default;
    ShadowText(const ShadowText&) = delete;
    ShadowText& operator=(const ShadowText&) = delete;
    ~ShadowText() { free(owned); }
};
bool device_shadow_text(uint64_t ieee, const char* key, const char* str_val, ShadowText* out);
// The same into out[0..cap), NUL-terminated, without allocating (the decoder's
// kept-state hook): false when the text is gone or does not fit (never cut).
bool device_shadow_text_copy(uint64_t ieee, const char* key, const char* str_val, char* out, size_t cap);

// Read current state. Returns number of attrs copied into out[0..max_count-1].
uint8_t device_shadow_get_attrs(uint64_t ieee,
                                ShadowAttr* out, uint8_t max_count);

// Every attr of `ieee`, copied into a buffer from PSRAM sized to fit (up to
// DEVICE_SHADOW_ATTR_MAX x 152 B, so never a stack array); the caller frees it
// with free(). Null with *count 0 when the device is unknown, holds nothing or
// memory runs out.
ShadowAttr* device_shadow_copy_attrs(uint64_t ieee, uint16_t* count);

// Read ONE attribute by key. Returns true and copies the matching slot into
// *out when the device exists and holds an attr whose key equals `key`;
// false otherwise. Lets callers avoid copying every slot just to read one.
//
// Lock contract (T10): takes ONLY the leaf s_mutex — no NVS, no
// event_bus_publish, no other lock acquired inside. Safe to call from the
// event-drain task. `out` must be non-null.
bool device_shadow_get_attr(uint64_t ieee, const char* key, ShadowAttr* out);

// Each attr of `ieee` read in place under the same leaf lock: no copy, no allocation, so it cannot fail for want of
// memory (the alarm's seeds). `fn` runs under that lock: it must take no lock, do no I/O and not call the shadow.
// False when the device is unknown, `fn` is null or the shadow is not up.
bool device_shadow_visit_attrs(uint64_t ieee, void (*fn)(const ShadowAttr& a, void* ctx), void* ctx);

// Per-device config CRUD.
bool device_shadow_set_config(uint64_t ieee, const DeviceConfig* cfg);
bool device_shadow_get_config(uint64_t ieee, DeviceConfig* out);

// Clear cached attr state for a rejoining device.
// The NVS blob is erased so stale data is not reloaded on the next boot.
void device_shadow_clear_attrs(uint64_t ieee);

// Drop one cached attr: from RAM now, from NVS at the device's next sweep (or
// flush_now). zhc_adapter uses it to retire a raw `dp_<id>` value saved while
// that Tuya datapoint was still unmapped. Publishes ATTR_REMOVED, so whoever
// shows the value drops it. False when the device or key is unknown.
bool device_shadow_remove_attr(uint64_t ieee, const char* key);

// Forget a device entirely (SHA-F3 / FINDINGS §9). Unlike
// device_shadow_clear_attrs — which only blanks attrs[] so a *rejoining*
// device starts clean while the slot lives on — this RECLAIMS the table slot
// (so a departed/mistyped ieee no longer permanently consumes one of the
// ZAP_MAX_DEVICES slots), deletes both per-device timers (so a churn workload
// can't exhaust the FreeRTOS timer pool), and erases BOTH NVS keys — the 'a'
// attr blob AND the 'c' config blob (clear_attrs erased only 'a', leaking 'c'
// in flash forever for removed devices).
//
// Call on a HARD device delete ("forget forever"), NOT on a soft
// DEVICE_LEAVE — soft-leave keeps the slot/NVS so a rejoin restores config +
// last-known state without a fresh interview (see zigbee_mgr on_zdo_leave_ind).
// No-op for an unknown ieee.
//
// Lock contract (T10 LEAF model): the slot zero/swap-with-last is done under
// the leaf s_mutex; the timer deletes (0-tick, non-blocking) happen under the
// lock like clear_attrs; the NVS erases run AFTER the lock is released (no
// nvs_* under s_mutex). No event_bus publish is performed. Safe to call from
// the HAP dispatcher / a DEVICE_DELETE handler; do NOT call from an event-bus
// FILTER (no emit involved, but keep parity with the other mutating APIs).
void device_shadow_remove(uint64_t ieee);

// Set per-device occupancy timeout: the user's choice of "no motion"
// interval, 0 = never clear occupancy. Marks it as chosen, so the device
// definition's default no longer applies. Returns false if device not found.
bool device_shadow_set_occupancy_timeout(uint64_t ieee, uint16_t timeout_s);

// "No motion" interval of a sensor that reports motion but never "no motion"
// (z2m option occupancy_timeout): the shadow synthesizes occupancy = false
// this many seconds after the last occupancy = true. `timeout_s` is the device
// definition's default (0 = it has none), used while the user has not chosen
// one. RAM only: the decode path (zhc_shadow_bridge) passes it with each
// occupancy report. Creates the entry, like device_shadow_set_config.
bool device_shadow_set_occupancy_default(uint64_t ieee, uint16_t timeout_s);

// The interval in force for `ieee`: the user's choice, else the default above
// (0 = none, or unknown device).
uint16_t device_shadow_get_occupancy_timeout(uint64_t ieee);

// Vibration reset of a sensor that reports vibration but never its end (z2m
// option vibration_timeout): the shadow synthesizes vibration = false this many
// seconds after the last vibration = true. `timeout_s` is the device
// definition's value (0 = none); no user choice. RAM only: the decode path
// (zhc_shadow_bridge) passes it with each vibration report. Creates the entry.
bool device_shadow_set_vibration_default(uint64_t ieee, uint16_t timeout_s);
// The vibration reset in force for `ieee` (0 = none, or unknown device).
uint16_t device_shadow_get_vibration_timeout(uint64_t ieee);

// The same for another key the definition resets (W6-H4): "running" -- z2m's legacy.fz.tuya_cover publishes
// running = false 3 s after the last running = true; a newer `running` report (true or false) stops or restarts the
// count, as z2m's clearTimeout. "vibration" is device_shadow_set_vibration_default. One such key per device. False for
// another key (or no memory).
bool device_shadow_set_reset_default(uint64_t ieee, const char* key, uint16_t timeout_s);
// The reset of `key` in force for `ieee` (0 = none, another key, or unknown device).
uint16_t device_shadow_get_reset_timeout(uint64_t ieee, const char* key);

// The rule both of the above apply: the user's value once chosen (0 = never),
// else `default_s`. For callers that hold a config and know the default.
inline uint16_t device_shadow_occupancy_effective(const DeviceConfig& c, uint16_t default_s) {
    return (c.occupancy_timeout_set || c.occupancy_timeout_s) ? c.occupancy_timeout_s : default_s;
}

// "No motion since" for any motion sensor (z2m option no_occupancy_since, one
// interval; see no_occupancy_since.h): after occupancy = false, the shadow
// publishes the synthetic attribute `no_occupancy_since` = `seconds` once that
// many seconds pass without motion, and 0 on the next motion. 0 = off. RAM
// only -- the caller persists it. Creates the entry, so a boot-time restore
// works before the device has reported.
bool     device_shadow_set_no_occupancy_since(uint64_t ieee, uint16_t seconds);
uint16_t device_shadow_get_no_occupancy_since(uint64_t ieee);

// Once after boot, with the device's options and its definition's defaults set: starts the countdowns a restart
// cut off, each with its full interval, for the values the restore brought back -- occupancy = 1, vibration /
// running = 1, and "no motion since" on occupancy = 0. Without it a sensor that never reports "no motion" stays
// occupied until its next motion, and what waits for the end of motion never runs.
void device_shadow_resume_timers(uint64_t ieee);

// A light's default fade (z2m option transition), in tenths of a second as on
// the wire: device_cmd takes it for every command that carries no transition of
// its own. 0 = an instant change, 0xFFFF = none (also the answer for an unknown
// device). RAM only -- the caller persists it. Creates the entry, so a boot-time
// restore works before the device has reported; a rejoin keeps it, a hard
// remove forgets it.
bool     device_shadow_set_transition_ds(uint64_t ieee, uint16_t ds);
uint16_t device_shadow_get_transition_ds(uint64_t ieee);

// Set per-device debounce window. 0 = disabled (every attr publishes
// immediately). Non-zero = coalesce repeated attrs by last-write-wins
// within the window. Used as "flood protection" for chatty devices
// (e.g. some Tuya thermostats that spam ~10 msg/s). Persisted to NVS.
bool device_shadow_set_debounce_ms(uint64_t ieee, uint32_t debounce_ms);

// Set per-device report rate-limit: at most one state update per `throttle_ms`
// window. The first report passes at once; later ones are held, the last value
// of each key, and go out together when the window ends, so no key is lost
// (debounce waits for a quiet moment instead). 0 = disabled. For flood-prone
// Tuya-DP sensors (air-quality monitors) that report every few seconds with no
// device-side reporting-interval control. Persisted to NVS.
bool device_shadow_set_throttle_ms(uint64_t ieee, uint32_t throttle_ms);
