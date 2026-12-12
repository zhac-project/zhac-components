// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Host regression: a rule `zigbee.set` action optimistically updates the
// device shadow after a successful send — mirroring the webui SET_ATTRIBUTE
// path (hap_dispatch.cpp). Many devices (esp. Tuya LED drivers) emit no
// attribute report after a command-driven change, so without this a
// rule-issued on/off never reflects in the shadow: the SPA reverts to the
// last-known value and the rule looks like it did nothing (even though the
// bulb obeyed the identical ZCL frame the webui path sends). Guarded on send
// success so a failed command writes no (lying) shadow value.
#include "simple_rules.h"
#include "event_bus.h"
#include "zigbee_pool.h"
#include "zcl_attribute.h"
#include "rule_store.h"
#include "zhc_adapter.h"   // ZHAC_EXPOSE_*

#include <cstdio>
#include <cstring>
#include <cstdint>
#include <string>

// Provided by stubs/host_stubs.cpp.
extern void        stub_pool_seed(const ZapDevice* dev);
extern void        stub_shadow_opt_reset(void);
extern int         stub_shadow_opt_count(void);
extern double      stub_adapter_last_float(void);
extern int         stub_adapter_float_sends(void);
extern uint64_t    stub_shadow_opt_ieee(void);
extern const char* stub_shadow_opt_key(void);
extern uint8_t     stub_shadow_opt_vt(void);
extern int32_t     stub_shadow_opt_val(void);
extern void        stub_adapter_send_set_result(bool r);
extern void        stub_adapter_kept_next(bool k);
extern void        stub_adapter_kept_always(bool k);
extern int         stub_keeps(void);
extern const char* stub_adapter_last_str_key(void);
extern const char* stub_adapter_last_str(void);
extern int         stub_adapter_str_sends(void);
extern void        stub_adapter_expose_type(const char* key, int type);
extern const char* stub_mqtt_last_payload(void);

static int s_failures = 0;
#define CHECK(cond, msg) do {                                         \
    if (cond) { printf("PASS: %s\n", msg); }                          \
    else      { printf("FAIL: %s\n", msg); s_failures++; }            \
} while (0)

static constexpr uint64_t kIeee = 0xaabbccddeeff0001ULL;   // synthetic test IEEE

// Publish one decoded attribute as a ZCL_ATTR event (drives the matcher).
static void publish_attr(const char* key, uint8_t vt, int32_t v) {
    Event ev{};
    ev.type = EventType::ZCL_ATTR;
    auto& ze = *reinterpret_cast<ZclAttrEvent*>(ev.data);
    ze.ieee = kIeee;
    ze.val_type = vt;
    std::strncpy(ze.key, key, ATTR_KEY_MAX - 1);
    ze.key[ATTR_KEY_MAX - 1] = '\0';
    ze.int_val = v;
    event_bus_publish(ev);
}

static void publish_attr_str(const char* key, const char* sval) {
    Event ev{};
    ev.type = EventType::ZCL_ATTR;
    auto& ze = *reinterpret_cast<ZclAttrEvent*>(ev.data);
    ze.ieee = kIeee;
    ze.val_type = VAL_STR;
    std::snprintf(ze.key, sizeof(ze.key), "%s", key);
    std::snprintf(ze.str_val, sizeof(ze.str_val), "%s", sval);
    event_bus_publish(ev);
}

static std::string g_script_value;
static void on_script(const char*, const SimpleRulesScriptEvent& ev) { g_script_value = ev.value ? ev.value : ""; }

static void drain() {
    for (int i = 0; i < 8; i++)
        if (event_bus_drain(EventType::ZCL_ATTR, 0) == 0) break;
}

int main() {
    event_bus_init();
    simple_rules_init();

    // One device named "lamp" so `zigbee.set "lamp" ...` resolves its target.
    ZapDevice dev{};
    dev.ieee_addr      = kIeee;
    dev.nwk_addr       = 0x1274;
    dev.endpoints[0]   = 1;
    dev.endpoint_count = 1;
    std::strncpy(dev.friendly_name, "lamp", sizeof(dev.friendly_name) - 1);
    std::strncpy(dev.model_id, "TS0503B", sizeof(dev.model_id) - 1);
    stub_pool_seed(&dev);

    uint16_t id = 0;

    // ── state=1 → optimistic (ieee, "state", VAL_BOOL, 1) ────────────────
    stub_shadow_opt_reset();
    CHECK(simple_rules_add("r_on",
            "ON lamp#occupancy=1 DO zigbee.set lamp state 1 ENDON", &id),
          "install state-on rule");
    publish_attr("occupancy", VAL_BOOL, 1);
    drain();
    CHECK(stub_shadow_opt_count() == 1,
          "zigbee.set state 1 writes the shadow exactly once");
    CHECK(stub_shadow_opt_ieee() == kIeee &&
          strcmp(stub_shadow_opt_key(), "state") == 0 &&
          stub_shadow_opt_vt() == VAL_BOOL &&
          stub_shadow_opt_val() == 1,
          "optimistic write = (ieee, state, VAL_BOOL, 1)");

    // ── state=0 → VAL_BOOL 0 ─────────────────────────────────────────────
    stub_shadow_opt_reset();
    CHECK(simple_rules_add("r_off",
            "ON lamp#contact=1 DO zigbee.set lamp state 0 ENDON", &id),
          "install state-off rule");
    publish_attr("contact", VAL_BOOL, 1);
    drain();
    CHECK(stub_shadow_opt_count() == 1 &&
          strcmp(stub_shadow_opt_key(), "state") == 0 &&
          stub_shadow_opt_vt() == VAL_BOOL &&
          stub_shadow_opt_val() == 0,
          "zigbee.set state 0 writes (state, VAL_BOOL, 0)");

    // ── a non-state key → VAL_INT ────────────────────────────────────────
    stub_shadow_opt_reset();
    CHECK(simple_rules_add("r_dim",
            "ON lamp#illuminance=1 DO zigbee.set lamp brightness 128 ENDON", &id),
          "install brightness rule");
    publish_attr("illuminance", VAL_INT, 1);
    drain();
    CHECK(stub_shadow_opt_count() == 1 &&
          strcmp(stub_shadow_opt_key(), "brightness") == 0 &&
          stub_shadow_opt_vt() == VAL_INT &&
          stub_shadow_opt_val() == 128,
          "zigbee.set brightness 128 writes (brightness, VAL_INT, 128)");

    // ── a decimal literal → float send, VAL_FLOAT ×100 in the shadow ────
    stub_shadow_opt_reset();
    CHECK(simple_rules_add("r_setp",
            "ON lamp#illuminance=2 DO zigbee.set lamp current_heating_setpoint 21.5 ENDON", &id),
          "install decimal setpoint rule");
    publish_attr("illuminance", VAL_INT, 2);
    drain();
    CHECK(stub_adapter_float_sends() == 1 && stub_adapter_last_float() > 21.49 &&
          stub_adapter_last_float() < 21.51,
          "zigbee.set ... 21.5 goes out as a float 21.5");
    CHECK(stub_shadow_opt_count() == 1 &&
          strcmp(stub_shadow_opt_key(), "current_heating_setpoint") == 0 &&
          stub_shadow_opt_vt() == VAL_FLOAT &&
          stub_shadow_opt_val() == 2150,
          "zigbee.set ... 21.5 writes (current_heating_setpoint, VAL_FLOAT, 2150)");

    // ── a value that is not a number → a text send (an enum, a mode) ────
    CHECK(simple_rules_add("r_mode",
            "ON lamp#illuminance=3 DO zigbee.set lamp effect colorloop ENDON", &id),
          "install text-value rule");
    publish_attr("illuminance", VAL_INT, 3);
    drain();
    CHECK(stub_adapter_str_sends() == 1 && strcmp(stub_adapter_last_str_key(), "effect") == 0 &&
          strcmp(stub_adapter_last_str(), "colorloop") == 0,
          "zigbee.set lamp effect colorloop goes out as the text \"colorloop\", not 0");
    CHECK(simple_rules_add("r_neg",
            "ON lamp#illuminance=4 DO zigbee.set lamp offset -5 ENDON", &id),
          "install negative-number rule");
    publish_attr("illuminance", VAL_INT, 4);
    drain();
    CHECK(stub_adapter_str_sends() == 1, "a negative number is still a number, not text");

    // ── on/off/true/false, any case, are 1/0 (as the cloud's rule compiler
    //    writes them): `state off` worked as 0 before values went out as text ──
    static const struct { const char* word; int32_t want; } kWords[] = {
        {"off", 0}, {"on", 1}, {"True", 1}, {"FALSE", 0}};
    int32_t trig = 10;
    for (const auto& w : kWords) {
        char rule[96], name[16];
        snprintf(name, sizeof(name), "r_w%d", (int)trig);
        snprintf(rule, sizeof(rule), "ON lamp#illuminance=%d DO zigbee.set lamp state %s ENDON", (int)trig, w.word);
        CHECK(simple_rules_add(name, rule, &id), "install on/off word rule");
        stub_shadow_opt_reset();
        publish_attr("illuminance", VAL_INT, trig++);
        drain();
        CHECK(stub_adapter_str_sends() == 1 && stub_shadow_opt_count() == 1 &&
              strcmp(stub_shadow_opt_key(), "state") == 0 && stub_shadow_opt_val() == w.want,
              "zigbee.set lamp state <on/off/true/false> goes out as 1/0, not text");
    }

    // ── the words stay words for an enum or a text key: `system_mode off` as 0 is an enum index (auto on
    //    one thermostat, heating stays on), `power_on_behavior on` as 1 is "off" on another. A binary key and
    //    a key without an expose are 1/0 as before ──
    stub_adapter_expose_type("system_mode", ZHAC_EXPOSE_ENUM);
    stub_adapter_expose_type("power_on_behavior", ZHAC_EXPOSE_ENUM);
    stub_adapter_expose_type("note", ZHAC_EXPOSE_STRING);
    stub_adapter_expose_type("child_lock", ZHAC_EXPOSE_BINARY);
    stub_adapter_expose_type("calibration", ZHAC_EXPOSE_NUMERIC);
    static const struct { const char* key; const char* word; const char* want; } kEnumWords[] = {
        {"system_mode", "off", "off"}, {"power_on_behavior", "on", "on"},
        {"system_mode", "OFF", "off"}, {"note", "True", "true"}, {"note", "false", "false"}};
    for (const auto& w : kEnumWords) {
        char rule[128], name[16];
        snprintf(name, sizeof(name), "r_w%d", (int)trig);
        snprintf(rule, sizeof(rule), "ON lamp#illuminance=%d DO zigbee.set lamp %s %s ENDON", (int)trig, w.key, w.word);
        CHECK(simple_rules_add(name, rule, &id), "install an on/off word rule on an enum / text key");
        const int sends = stub_adapter_str_sends();
        stub_shadow_opt_reset();
        publish_attr("illuminance", VAL_INT, trig++);
        drain();
        CHECK(stub_adapter_str_sends() == sends + 1 && strcmp(stub_adapter_last_str_key(), w.key) == 0 &&
                  strcmp(stub_adapter_last_str(), w.want) == 0 && stub_shadow_opt_count() == 0,
              "zigbee.set <enum / text key> <on/off/true/false> goes out as the lower-case word, not 1/0");
    }
    static const struct { const char* key; const char* word; int32_t want; } kNumWords[] = {
        {"child_lock", "off", 0}, {"child_lock", "on", 1}, {"window_detection", "off", 0},
        {"window_detection", "True", 1}, {"calibration", "on", 1}};
    for (const auto& w : kNumWords) {   // binary, no expose, numeric
        char rule[128], name[16];
        snprintf(name, sizeof(name), "r_w%d", (int)trig);
        snprintf(rule, sizeof(rule), "ON lamp#illuminance=%d DO zigbee.set lamp %s %s ENDON", (int)trig, w.key, w.word);
        CHECK(simple_rules_add(name, rule, &id), "install an on/off word rule on a binary / unlisted key");
        const int sends = stub_adapter_str_sends();
        stub_shadow_opt_reset();
        publish_attr("illuminance", VAL_INT, trig++);
        drain();
        CHECK(stub_adapter_str_sends() == sends && stub_shadow_opt_count() == 1 &&
                  strcmp(stub_shadow_opt_key(), w.key) == 0 && stub_shadow_opt_val() == w.want,
              "zigbee.set <binary / unlisted key> <on/off/true/false> still goes out as 1/0");
    }

    // ── z2m values longer than 19 characters (round 2026-12-07 C4): a value of up
    //    to ATTR_STR_MAX - 1 goes out whole, a longer one is refused at save,
    //    never cut ──────────────────────────────────────────────────────────
    {
        const std::string mode = "manual_control_with_external_sensor_and_window_detection";   // 56
        const std::string longest(ATTR_STR_MAX - 1, 'v');
        int trig = 30;
        for (const std::string* v : {&mode, &longest}) {
            const std::string rule = "ON lamp#illuminance=" + std::to_string(trig) + " DO zigbee.set lamp mode " + *v + " ENDON";
            CHECK(simple_rules_add("r_long", rule.c_str(), &id), "a zigbee.set value of 40+ characters is accepted");
            const int sends = stub_adapter_str_sends();
            publish_attr("illuminance", VAL_INT, trig++);
            drain();
            CHECK(stub_adapter_str_sends() == sends + 1 && strcmp(stub_adapter_last_str(), v->c_str()) == 0,
                  "... and fires with the whole value");
        }
        const std::string over = "ON lamp#illuminance=40 DO zigbee.set lamp mode " + std::string(ATTR_STR_MAX, 'v') + " ENDON";
        CHECK(!simple_rules_add("r_over", over.c_str(), &id) && strstr(dsl_last_error(), "value too long (max 95)"),
              "a value over ATTR_STR_MAX - 1 is refused: value too long (max 95)");

        // A trigger literal as long: matched whole.
        const std::string preset = "comfort_preset_for_the_living_room_evening";   // 42
        CHECK(simple_rules_add("r_lit", ("ON lamp#preset=\"" + preset + "\" DO zigbee.set lamp brightness 41 ENDON").c_str(), &id),
              "a trigger literal of 40+ characters is accepted");
        stub_shadow_opt_reset();
        publish_attr_str("preset", preset.c_str());
        drain();
        CHECK(stub_shadow_opt_count() == 1 && stub_shadow_opt_val() == 41, "... and matches the whole value");

        // A rule saved before (RuleSlot.src text, as NVS holds it) still loads and runs.
        RuleSlot slot{};
        slot.rule_id = 900;
        slot.enabled = 1;
        const char kSaved[] = "ON lamp#illuminance=42 DO zigbee.set lamp effect colorloop ENDON";
        slot.src_len = sizeof(kSaved) - 1;
        std::memcpy(slot.src, kSaved, sizeof(kSaved));
        rule_store_mark_dirty(&slot);
        simple_rules_reload();
        const int sends = stub_adapter_str_sends();
        publish_attr("illuminance", VAL_INT, 42);
        drain();
        CHECK(stub_adapter_str_sends() == sends + 1 && strcmp(stub_adapter_last_str(), "colorloop") == 0,
              "a saved rule loads and runs after a reload");
    }

    // ── The trigger value at full width (round 2026-12-07 C4 fix 1): %value%, the
    //    fired line and script.run's ev.value carry a 37-character action whole
    //    (they stopped at 31) ─────────────────────────────────────────────────
    {
        const std::string v37 = "unlock_failure_invalid_pin_or_id_hold";
        simple_rules_set_script_hook(on_script);
        CHECK(simple_rules_add("r_val", "ON lamp#action DO zigbee.set lamp mode %value% ; script.run \"s\" ; publish t/x %value% ENDON", &id),
              "install a %value% / script.run / publish rule");
        const int sends = stub_adapter_str_sends();
        publish_attr_str("action", v37.c_str());
        drain();
        CHECK(v37.size() == 37 && stub_adapter_str_sends() == sends + 1 && stub_adapter_last_str() == v37,
              "%value% carries a 37-character value whole");
        CHECK(g_script_value == v37, "script.run's ev.value carries it whole");
        CHECK(stub_mqtt_last_payload() == v37, "a publish of %value% carries it whole");
        CHECK(stub_log_count('I', ("(lamp#action=" + v37 + ")").c_str()) == 1, "the fired line shows it whole");
    }

    // ── C10 fix round 1 (M1): a state-only write (kept, no frame) is a state change rules see ─────────
    stub_shadow_opt_reset();
    CHECK(simple_rules_add("r_keep", "ON lamp#vibration=1 DO zigbee.set lamp linkage 1 ENDON", &id) &&
              simple_rules_add("r_linked", "ON lamp#linkage=1 DO zigbee.set lamp state 1 ENDON", &id),
          "install a rule that keeps linkage and one that fires on it");
    stub_adapter_kept_next(true);   // the converter keeps linkage in the device's state, no frame
    publish_attr("vibration", VAL_BOOL, 1);
    drain();
    CHECK(stub_shadow_opt_count() == 1 && strcmp(stub_shadow_opt_key(), "state") == 0,
          "the kept linkage=1 fires the rule on linkage (it reached the rules as ZCL_ATTR)");

    // ── C10 fix round 2 (N2): state-only writes cannot loop. A rule that writes what triggered it stops at the
    //    shadow (same value: no event); two rules that write a key back and forth stop at MAX_EVENT_HOPS (8), as
    //    the engine's own event chains do. A real device's write is paced by the radio and its report has hop 0.
    stub_adapter_kept_always(true);
    {
        const int before = stub_keeps();
        CHECK(simple_rules_add("r_self", "ON lamp#mode9=1 DO zigbee.set lamp mode9 1 ENDON", &id),
              "install a rule that writes what triggered it");
        publish_attr("mode9", VAL_INT, 1);
        int passes = 0;
        while (passes < 64 && event_bus_drain(EventType::ZCL_ATTR, 0) > 0) passes++;
        CHECK(passes < 64 && stub_keeps() - before == 1, "  it keeps the value once and stops (no event for the same value)");
    }
    {
        const int before = stub_keeps();
        CHECK(simple_rules_add("r_ping", "ON lamp#flip=1 DO zigbee.set lamp flip 2 ENDON", &id) &&
                  simple_rules_add("r_pong", "ON lamp#flip=2 DO zigbee.set lamp flip 1 ENDON", &id),
              "install two rules that write a state-only key back and forth");
        publish_attr("flip", VAL_INT, 1);
        int passes = 0;
        while (passes < 64 && event_bus_drain(EventType::ZCL_ATTR, 0) > 0) passes++;
        const int n = stub_keeps() - before;
        printf("  flip: %d kept writes, %d drain passes\n", n, passes);
        CHECK(passes < 64 && n >= 2 && n <= 8, "  the chain is cut at MAX_EVENT_HOPS");
    }
    stub_adapter_kept_always(false);

    // ── failed send → NO shadow write (never lie about a command that
    //    didn't go out) ───────────────────────────────────────────────────
    stub_shadow_opt_reset();
    stub_adapter_send_set_result(false);
    CHECK(simple_rules_add("r_fail",
            "ON lamp#smoke=1 DO zigbee.set lamp state 1 ENDON", &id),
          "install fail-path rule");
    publish_attr("smoke", VAL_BOOL, 1);
    drain();
    CHECK(stub_shadow_opt_count() == 0,
          "failed zigbee.set writes NO optimistic shadow value");
    stub_adapter_send_set_result(true);

    printf("%s (%d failure%s)\n", s_failures ? "FAILED" : "OK",
           s_failures, s_failures == 1 ? "" : "s");
    return s_failures ? 1 : 0;
}
