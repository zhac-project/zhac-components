// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: Apache-2.0
//
// Host test for zcl_attribute.h (P4-T28, FINDINGS §8): the set helpers
// must never call strncpy(dst, NULL, n) (UB). A null key — or null val —
// must yield a well-defined empty string instead of crashing on the
// decode path. Also exercises normal population + the documented key /
// value truncation behaviour.
//
// ZCL_ATTR_ASSERT_KEY_FITS is intentionally LEFT OFF here (firmware
// default) so over-long keys truncate rather than abort — matches the
// production code path. The null-guard must hold regardless of the
// assert macro.

#include "zcl_attribute.h"

#include <cstring>
#include <cstdio>
#include <initializer_list>

static int s_failures = 0;
#define CHECK(cond, msg) do {                                         \
    if (cond) { printf("PASS: %s\n", msg); }                          \
    else      { printf("FAIL: %s\n", msg); s_failures++; }            \
} while (0)

int main() {
    // ── 1. Normal INT population ────────────────────────────────────────
    {
        ZclAttribute a{};
        zcl_attr_set_int(&a, "on_off", 1, VAL_BOOL);
        CHECK(std::strcmp(a.key, "on_off") == 0, "int: key copied");
        CHECK(a.val_type == VAL_BOOL && a.int_val == 1, "int: value/type set");
    }

    // ── 2. Null key on set_int → empty string, no crash ─────────────────
    {
        ZclAttribute a{};
        std::memset(a.key, 0x7F, sizeof(a.key));   // poison
        zcl_attr_set_int(&a, nullptr, 42);
        CHECK(a.key[0] == '\0', "int: null key → empty string (no UB)");
        CHECK(a.int_val == 42, "int: value still set with null key");
    }

    // ── 3. Normal STR population ────────────────────────────────────────
    {
        ZclAttribute a{};
        zcl_attr_set_str(&a, "action", "single");
        CHECK(std::strcmp(a.key, "action") == 0, "str: key copied");
        CHECK(a.val_type == VAL_STR &&
              std::strcmp(a.str_val, "single") == 0, "str: value copied");
    }

    // ── 4. Null key on set_str → empty key, val still copied ────────────
    {
        ZclAttribute a{};
        std::memset(a.key, 0x7F, sizeof(a.key));
        zcl_attr_set_str(&a, nullptr, "kept");
        CHECK(a.key[0] == '\0', "str: null key → empty string (no UB)");
        CHECK(std::strcmp(a.str_val, "kept") == 0, "str: val copied despite null key");
    }

    // ── 5. Null val on set_str → empty string (regression: already guarded)
    {
        ZclAttribute a{};
        zcl_attr_set_str(&a, "k", nullptr);
        CHECK(std::strcmp(a.key, "k") == 0, "str: key copied with null val");
        CHECK(a.str_val[0] == '\0', "str: null val → empty string (no UB)");
    }

    // ── 6. Both null → both empty, no crash ─────────────────────────────
    {
        ZclAttribute a{};
        zcl_attr_set_str(&a, nullptr, nullptr);
        CHECK(a.key[0] == '\0' && a.str_val[0] == '\0',
              "str: null key AND val → both empty (no UB)");
    }

    // ── 7. Over-long key truncates to ATTR_KEY_MAX-1 + NUL ──────────────
    {
        ZclAttribute a{};
        char longkey[64];
        std::memset(longkey, 'x', sizeof(longkey));
        longkey[sizeof(longkey) - 1] = '\0';
        zcl_attr_set_int(&a, longkey, 5);
        CHECK(std::strlen(a.key) == (size_t)(ATTR_KEY_MAX - 1),
              "int: over-long key truncated to ATTR_KEY_MAX-1");
        CHECK(a.key[ATTR_KEY_MAX - 1] == '\0', "int: key NUL-terminated");
    }

    // ── 8. VAL_FLOAT: zcl_attr_set_float stores value×100 tagged VAL_FLOAT ──
    {
        ZclAttribute a{};
        zcl_attr_set_float(&a, "temperature", 26.5f);
        CHECK(a.val_type == VAL_FLOAT, "float: val_type is VAL_FLOAT (not VAL_INT)");
        CHECK(a.int_val == 2650, "float: 26.5 stored as int_val 2650 (x100)");
    }

    // ── 9. Device timers' read keys: on_at / off_at, on_at_<gang> / off_at_<gang> ──
    {
        for (const char* k : {"on_at", "off_at", "on_at_l1", "off_at_left"})
            CHECK(zcl_attr_key_is_timer_read(k), k);
        for (const char* k : {"on_attr", "off_attr", "on_for", "off_in_l1", "state", "", "on_a"})
            CHECK(!zcl_attr_key_is_timer_read(k), "not a timer read key");
        CHECK(!zcl_attr_key_is_timer_read(nullptr), "timer read: null key is none");
    }

    // ── 10. Per-channel keys: zcl_attr_key_channel(key, base) ──
    {
        struct Want { const char* key; const char* base; int ch; };
        for (const Want& w : {Want{"water_leak", "water_leak", 0}, {"water_leak_alarm_1", "water_leak", 1},
                              {"water_leak_alarm_2", "water_leak", 2}, {"contact_l1", "contact", 1},
                              {"water_leak_l2", "water_leak", 2}, {"occupancy_10", "occupancy", 10},
                              {"occupancy_left", "occupancy", 1}, {"occupancy_right", "occupancy", 2},
                              {"battery_low_1", "battery_low", 1}, {"carbon_monoxide_alarm_2", "carbon_monoxide", 2}})
            CHECK(zcl_attr_key_channel(w.key, w.base) == w.ch, w.key);
        // Every z2m channel name of these bases (oracle z2m_exposes.json, zigbee-herdsman-converters v26.139.0).
        struct Pos { const char* key; const char* base; };
        for (const Pos& p : {Pos{"battery_low_1", "battery_low"}, {"carbon_monoxide_alarm_1", "carbon_monoxide"},
                             {"carbon_monoxide_alarm_2", "carbon_monoxide"}, {"contact_alarm_1", "contact"},
                             {"contact_alarm_2", "contact"}, {"gas_alarm_1", "gas"}, {"gas_alarm_2", "gas"},
                             {"occupancy_1", "occupancy"}, {"occupancy_2", "occupancy"}, {"occupancy_3", "occupancy"},
                             {"occupancy_4", "occupancy"}, {"occupancy_5", "occupancy"}, {"occupancy_6", "occupancy"},
                             {"occupancy_7", "occupancy"}, {"occupancy_8", "occupancy"}, {"occupancy_9", "occupancy"},
                             {"occupancy_10", "occupancy"}, {"occupancy_alarm_1", "occupancy"}, {"occupancy_alarm_2", "occupancy"},
                             {"occupancy_left", "occupancy"}, {"occupancy_right", "occupancy"}, {"smoke_alarm_1", "smoke"},
                             {"smoke_alarm_2", "smoke"}, {"water_leak_alarm_1", "water_leak"}, {"water_leak_alarm_2", "water_leak"}})
            CHECK(zcl_attr_key_channel(p.key, p.base) > 0, p.key);
        // Every other z2m property that starts with one of these bases (the same oracle), the task's examples
        // and the library's own: a different property, never a channel. Bases: contact occupancy presence vibration
        // water_leak smoke gas carbon_monoxide tamper battery_low.
        static const char* const kBases[] = {"contact", "occupancy", "presence", "vibration", "water_leak", "smoke",
                                             "gas", "carbon_monoxide", "tamper", "battery_low"};
        for (const char* k : {"carbon_monoxide_value", "contact_last_changed", "contact_mode", "gas_counter_set", "gas_density",
                              "gas_sensitivity", "gas_sensor_state", "gas_value", "gas_valve_state", "occupancy_and",
                              "occupancy_distance", "occupancy_hold_time", "occupancy_in", "occupancy_level", "occupancy_or",
                              "occupancy_out", "occupancy_sensitivity", "occupancy_status", "occupancy_timeout", "presence_delay",
                              "presence_detect_sensitivity_level", "presence_detection_options", "presence_distance",
                              "presence_event", "presence_hold_time", "presence_hold_time_level", "presence_illuminance_switch",
                              "presence_keep_time", "presence_potential", "presence_sensitivity", "presence_sensitivity_10",
                              "presence_sensitivity_3", "presence_sensitivity_4", "presence_sensitivity_5",
                              "presence_sensitivity_6", "presence_sensitivity_7", "presence_sensitivity_8",
                              "presence_sensitivity_9", "presence_sensor_sensitivity", "presence_state", "presence_status",
                              "presence_switch", "presence_threshold", "presence_time", "presence_timeout",
                              "smoke_alarm_silenced", "smoke_battery", "smoke_concentration", "smoke_density",
                              "smoke_density_dbm", "smoke_level", "smoke_sensor_state", "smoke_state", "smoke_unit",
                              "smoke_value", "tamper_alarm", "tamper_alarm_switch", "tamper_last_changed", "vibration_count",
                              "vibration_delay", "vibration_detection", "vibration_detection_enabled",
                              "vibration_detection_sensitivity", "vibration_gear", "vibration_intensity", "vibration_limit",
                              "vibration_mode", "vibration_sensitivity", "vibration_siren", "vibration_siren_duration",
                              "water_leak_alarm_control", "water_leak_buzzer", "water_leak_buzzer_alarm_mode",
                              // the task's examples, and names the library has that z2m does not
                              "water_leak_alarm_delay", "contact_sensitivity", "water_leak_alarm", "smoke_alarm", "gas_alarm",
                              "water_leak_detected", "vibration_detected", "smoke_active", "gas_active", "presence_5min",
                              "contact_open", "occupancy_off",
                              // shapes the rule refuses
                              "water_leak_", "water_leak_alarm_", "water_leak_l", "water_leak_1234", "water_leak_alarm_x",
                              "water_leaks", "water_leak_l1x", "contact_L1"}) {
            bool any = false;
            for (const char* b : kBases) any = any || zcl_attr_key_channel(k, b) >= 0;
            CHECK(!any, k);
        }
        CHECK(zcl_attr_key_channel(nullptr, "contact") < 0 && zcl_attr_key_channel("contact", nullptr) < 0 &&
              zcl_attr_key_channel("", "contact") < 0 && zcl_attr_key_channel("contact_1", "contact_1") == 0,
              "channel: null and empty keys are none; the base itself is channel 0");
    }

    {   // Secrets: never logged, kept or retained (ZR-06; W6-T7b5 review C1: Easyiot ZB-ZL01 PINs, Tuya lock codes).
        static const char* const kSecret[] = {"action_code", "pin_code", "unlock_door", "unlock_door_with_timeout",
                                              "ephemeral_pin_code", "admin_code", "last_added_user_code"};
        for (const char* k : kSecret) CHECK(zcl_attr_key_is_secret(k), k);
        static const char* const kNot[] = {"user", "user_type", "user_enabled", "action_user", "ephemeral_clear_pin_code",
                                           "ephemeral_clear_all_pin_code", "master_pin_mode", "learned_ir_code",
                                           "ir_code_to_send", "rf_code", "error_code", "action", "pin_codes",
                                           "action_codex", "pin_code_", ""};
        for (const char* k : kNot) CHECK(!zcl_attr_key_is_secret(k), k);
        CHECK(!zcl_attr_key_is_secret(nullptr), "secret: null key is none");
        // Fix round 2 (M1): a secret on one endpoint, `<secret>_<label>` (z2m's endpoint suffix), is a secret too.
        static const char* const kSuffixed[] = {"action_code_l1", "pin_code_2", "admin_code_left", "unlock_door_top",
                                                "last_added_user_code_l12"};
        for (const char* k : kSuffixed) CHECK(zcl_attr_key_is_secret(k), k);
    }

    printf("\n%s — %d failure(s)\n", s_failures ? "FAILED" : "ALL PASS",
           s_failures);
    return s_failures ? 1 : 0;
}
