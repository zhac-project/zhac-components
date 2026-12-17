// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: Apache-2.0
// One decoded Zigbee attribute — string-keyed. Replaces the integer-ID
// `attr_key_id_t` layout from the retired `components/attr_keys/` table.
// Lives in zap_common so every consumer (device_shadow, event_bus,
// zigbee_mgr, simple_rules, lua_engine, hap_dispatch) shares the same
// struct without depending on any legacy component.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

// Value type tag. Replaces the old `attr_val_type_t` enum.
enum ValType : uint8_t {
    VAL_NONE = 0,
    VAL_INT  = 1,  // int_val interpreted as int32_t
    VAL_BOOL = 2,  // int_val interpreted as 0/1
    VAL_STR  = 3,  // str_val holds a null-terminated string
    VAL_FLOAT = 4, // int_val holds value × 100 (2-dp fixed point). A DISPLAY-layer
                   // tag: JSON encoders unscale it (÷100) so the UI shows natural
                   // units, while rules/Lua keep comparing the raw ×100 integer
                   // (the DSL/script convention — e.g. `temperature>2500` = 25.00).
};

// Key / value buffer sizes. Schema v6 widened both:
//   ATTR_KEY_MAX 20→28 covers `color_temperature_startup` (25 chars +
//   NUL), `color_temperature_min/max`, `hue_powerup_behavior`,
//   `power_outage_count`. v5's 20-cap silently truncated these and
//   made distinct exposes share a 19-char prefix in the shadow cache
//   (SHA-F1 in docs/FINDINGS.md).
//   ATTR_STR_MAX 32→48 covers compound action labels emitted by Tuya /
//   Aqara devices, e.g. `brightness_step_up_color_temperature_step_up`
//   (43 chars + NUL), `hue_and_saturation_move_stop` (28), various
//   `single_long_press_release` permutations (SHA-F8).
// z2m parity (2026-12-07) widened both again: ATTR_KEY_MAX 28→48 (z2m's
// longest property is 47 characters, e.g.
// `temperature_setpoint_hold_duration_water`; 701 z2m keys were over 27) and
// ATTR_STR_MAX 48→96 (Aqara SRTS-A01 `schedule_settings` reaches 83 bytes).
// The shadow's flash records do not depend on them any more (variable length,
// device_shadow.cpp); the v1 records written at 28/48 are still read. The
// event-bus payload grew with them (event_bus.h, Event::data).
static constexpr uint8_t ATTR_KEY_MAX = 48;
static constexpr uint8_t ATTR_STR_MAX = 96;

// A text value end to end (round 2026-12-07 C10): up to ZHAC_TEXT_MAX - 1 bytes
// (1023) from the decoder, the set path, the shadow, WS, REST, MQTT and Home
// Assistant -- a composite as JSON text (a schedule with many transitions, an
// FP400 zone list, a valve's history). A slot (str_val) still holds
// ATTR_STR_MAX - 1: a longer text lives in the shadow's long-text table
// (device_shadow_text_put) and the slot holds its marker, kZclLongMark and the
// text's hash as 8 hex digits, which changes when the text does. Readers show
// the text through device_shadow_text. Rules and Lua events see the marker.
static constexpr std::size_t ZHAC_TEXT_MAX = 1024;
static constexpr char        kZclLongMark  = '\x1E';
static constexpr std::size_t kZclLongMarkLen = 9;   // the mark + 8 hex digits
// A decoded text that starts with this byte is JSON (an object or array: a z2m list or composite expose such as the
// FP400 zone list): the hub strips it, keeps the text as JSON (device_shadow_text_put `json`) and publishes it as JSON
// on WS, REST and MQTT, as z2m does; JSON that does not parse goes out as text (C10 fix round 1). The library sets it
// (embedded-zhc, phase B: the same value).
static constexpr char        kZclJsonMark  = '\x1D';

struct __attribute__((packed)) ZclAttribute {
    char     key[ATTR_KEY_MAX];   // 0-47   null-terminated
    uint8_t  val_type;            // 48     ValType
    uint8_t  hop;                 // 49     rule hops behind a state-only write (C10 fix round 2); 0 = a report
    uint16_t cluster;             // 50-51  origin cluster (0 if synthetic)
    uint16_t attr_id;             // 52-53  origin attr id (0 if synthetic)
    uint16_t _pad2;               // 54-55
    union {
        int32_t int_val;                // 56-59  when val_type==VAL_INT/BOOL
        char    str_val[ATTR_STR_MAX];  // 56-151 when val_type==VAL_STR
    };
};
static_assert(sizeof(ZclAttribute) == 152);

// Values that are secrets, not device state (review 2026-10-24 ZR-06): the
// PIN typed on an alarm keypad, which fz_ias_ace_arm decodes as action_code,
// and a door lock's user PIN as it is set (tz_lock_pin_code, "<user>:<pin>").
// Round 2026-12-07 W6-T7b5 review C1, from an audit of embedded-zhc's keys:
// Easyiot ZB-ZL01's unlock_door (the PIN), unlock_door_with_timeout and
// ephemeral_pin_code (objects carrying a PIN), and the Tuya locks' admin_code
// (Daewoo WKE502Z, Immax) and last_added_user_code (the code a user entered).
// Such a value goes out once with its press (rules, Lua, the hub page, MQTT
// without retain) and is never logged, kept in the shadow or saved.
inline constexpr const char* kZclSecretKeys[] = {"action_code",  "pin_code",           "unlock_door",
                                                 "unlock_door_with_timeout", "ephemeral_pin_code",
                                                 "admin_code",   "last_added_user_code"};

// The key itself, or the key on one endpoint (`<secret>_<label>`, z2m's endpoint suffix: action_code_l1, pin_code_2):
// any non-empty label, so a definition's own endpoint names are covered too (fix round 2, M1).
inline bool zcl_attr_key_is_secret(const char* key) {
    if (!key) return false;
    for (const char* k : kZclSecretKeys) {
        const std::size_t n = std::strlen(k);
        if (std::strncmp(key, k, n) == 0 && (key[n] == '\0' || (key[n] == '_' && key[n + 1] != '\0'))) return true;
    }
    return false;
}

// A press: `action`, or `action_<x>` (a gang's action_1, action_angle, ...). z2m never keeps one in a device's state
// (state.ts CACHE_IGNORE_PROPERTIES: "action", "action_.*"), so it never sends one again: published once, not retained.
inline bool zcl_attr_key_is_action(const char* key) {
    return key && std::strncmp(key, "action", 6) == 0 && (key[6] == '\0' || key[6] == '_');
}

// Keys that are events, not state, in one list for every consumer (SLS W6-B fix round 1): a press (above), the
// legacy click / event / scene, and Inovelli's notificationComplete (z2m publishes "" right after it). Every report
// counts (simple_rules), and a republish of the device's kept values never sends the last one again (ha_bridge).
inline bool zcl_attr_key_is_momentary(const char* key) {
    if (zcl_attr_key_is_action(key)) return true;
    static constexpr const char* kMomentary[] = {"click", "event", "scene", "notificationComplete"};
    for (const char* k : kMomentary)
        if (key && std::strcmp(key, k) == 0) return true;
    return false;
}

// The device timers' read keys on_at / off_at and on_at_<gang> / off_at_<gang>: the hub's own news, not the
// device's (no heard-from), and never persisted (the deadline lives in the timer store).
inline bool zcl_attr_key_is_timer_read(const char* key) {
    if (!key) return false;
    return std::strncmp(key, "on_at", ATTR_KEY_MAX) == 0 || std::strncmp(key, "off_at", ATTR_KEY_MAX) == 0 ||
           std::strncmp(key, "on_at_", 6) == 0 || std::strncmp(key, "off_at_", 7) == 0;
}

// Is `key` one channel of the property `base`? z2m names a property per channel `<base>_<label>` (an endpoint-map
// label: occupancy_1, contact_l1, occupancy_left) and the IAS zone's two alarm bits `<base>_alarm_1` / `_alarm_2`
// (LPC-V1's water_leak_alarm_1). The definition, which knows its labels, is not at hand where keys are matched
// (an attribute report, the exposes JSON), so the suffix is judged by its shape alone: alarm_<n>, <n>, l<n>
// (n: 1 to 3 digits), left, right. That covers every channel name of the safety and Home Assistant binary keys
// in z2m and in embedded-zhc, and no other property starting with such a base (water_leak_alarm_delay,
// occupancy_timeout, presence_sensitivity_3: test/host/test_zcl_attribute.cpp holds z2m's whole list).
// Returns the channel: 0 for `base` itself, n for the shapes with a number (so `<base>_0` is 0 too), 1 for left,
// 2 for right; -1 when `key` is something else.
inline int zcl_attr_key_channel(const char* key, const char* base) {
    if (!key || !base) return -1;
    const std::size_t n = std::strlen(base);
    if (std::strncmp(key, base, n) != 0) return -1;
    const char* s = key + n;
    if (!*s) return 0;
    if (*s++ != '_') return -1;
    if (std::strcmp(s, "left") == 0) return 1;
    if (std::strcmp(s, "right") == 0) return 2;
    if (std::strncmp(s, "alarm_", 6) == 0) s += 6;
    else if (*s == 'l') s++;
    const std::size_t digits = std::strlen(s);
    if (digits < 1 || digits > 3) return -1;
    int ch = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return -1;
        ch = ch * 10 + (*s - '0');
    }
    return ch;
}

// ZCL plumbing every device carries, never a support gap (the support level, R4): Basic, Identify, Groups, Scenes,
// Time, OTA, Poll Control, Green Power, Diagnostics, Touchlink on a device's input side (it serves them) ...
inline bool zcl_cluster_is_housekeeping_in(uint16_t c) {
    switch (c) {
        case 0x0000: case 0x0003: case 0x0004: case 0x0005: case 0x000A:
        case 0x0019: case 0x0020: case 0x0021: case 0x0B05: case 0x1000:
            return true;
        default:
            return false;
    }
}
// ... and the ones it only asks of the hub on its output side (Basic, Identify, Time, OTA, Poll Control, Touchlink). An
// output cluster beyond these is a command the device sends, which the generic fallback does not read.
inline bool zcl_cluster_is_housekeeping_out(uint16_t c) {
    switch (c) {
        case 0x0000: case 0x0003: case 0x000A: case 0x0019: case 0x0020: case 0x1000:
            return true;
        default:
            return false;
    }
}

// Defense in depth — packed-struct rearrangements that preserve sizeof
// would silently shift the union and corrupt every NVS-loaded blob
// (SHA-F11). These fail the build the moment the layout drifts.
static_assert(offsetof(ZclAttribute, val_type) == ATTR_KEY_MAX);
static_assert(offsetof(ZclAttribute, int_val)  == 56);

// Helper: populate an INT/BOOL attribute by name. The optional
// `ZCL_ATTR_ASSERT_KEY_FITS` macro turns silent key truncation into a
// hard abort — useful in host tests; firmware leaves it off so a
// runaway vendor port cannot brick the device.
inline void zcl_attr_set_int(ZclAttribute* a, const char* key,
                              int32_t val, ValType t = VAL_INT) {
    // strncpy(dst, NULL, n) is UB; the assert macro only guarded against
    // an over-long key, not a null one (FINDINGS §8). Substitute "" so a
    // null key yields a well-defined empty-keyed attribute instead of a
    // crash on the decode path.
    if (!key) key = "";
#ifdef ZCL_ATTR_ASSERT_KEY_FITS
    if (std::strlen(key) >= ATTR_KEY_MAX) std::abort();
#endif
    std::strncpy(a->key, key, ATTR_KEY_MAX - 1);
    a->key[ATTR_KEY_MAX - 1] = '\0';
    a->val_type = static_cast<uint8_t>(t);
    a->int_val  = val;
    a->cluster  = 0;
    a->attr_id  = 0;
}

// Helper: populate a FLOAT attribute by name. Stored as int_val = value × 100
// (2-dp fixed point), val_type VAL_FLOAT — the ×100 matches the shadow bridge so
// the JSON encoders unscale identically. Truncates (matches the bridge); 2 dp is
// the practical resolution for temperature / humidity / percent values.
inline void zcl_attr_set_float(ZclAttribute* a, const char* key, float val) {
    zcl_attr_set_int(a, key, static_cast<int32_t>(val * 100.0f), VAL_FLOAT);
}

// Helper: populate a STR attribute by name.
inline void zcl_attr_set_str(ZclAttribute* a, const char* key,
                              const char* val) {
    // Guard BOTH operands: `val` was already null-checked at the copy
    // site, but `key` reached strncpy raw — a null key is UB (FINDINGS
    // §8). Substitute "" for either so the decode path can't crash.
    if (!key) key = "";
#ifdef ZCL_ATTR_ASSERT_KEY_FITS
    if (std::strlen(key) >= ATTR_KEY_MAX) std::abort();
#endif
    std::strncpy(a->key, key, ATTR_KEY_MAX - 1);
    a->key[ATTR_KEY_MAX - 1] = '\0';
    a->val_type = VAL_STR;
    std::strncpy(a->str_val, val ? val : "", ATTR_STR_MAX - 1);
    a->str_val[ATTR_STR_MAX - 1] = '\0';
    a->cluster  = 0;
    a->attr_id  = 0;
}
