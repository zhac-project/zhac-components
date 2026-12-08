// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Structural coverage of dsl_parse — the `ON <trigger> DO <actions> ENDON`
// grammar and its field limits, complementing test_integrity (which owns the
// numeric-literal edges, the action-section overflow, and id/capacity):
//   • every top-level ParseResult path (NO_ON / NO_DO / NO_ENDON / BAD_TRIGGER
//     / OK) incl. the "ON " and " DO " spacing rules and leading-ws tolerance;
//   • field-length limits — attr_key (max ATTR_KEY_MAX-1 = 47, z2m's longest),
//     string value (max ATTR_STR_MAX-1 = 95), trigger
//     secondary key (max 63) reject on overflow; action args truncate;
//   • trigger-type structural parse (DEVICE_ATTR / System#Boot / Time#Cron= /
//     Event# / Rules#Timer= / Mqtt#) inspected on the public ParsedRule;
//   • friendly-name → IEEE resolution (resolved name filters by device; an
//     unresolved name is inert; names use the full friendly_name width).
#include "simple_rules.h"
#include "event_bus.h"
#include "zigbee_pool.h"
#include "zcl_attribute.h"

#include <cstdio>
#include <cstring>
#include <cstdint>
#include <string>

extern void        stub_pool_seed(const ZapDevice* dev);
extern void        stub_shadow_opt_reset(void);
extern int         stub_shadow_opt_count(void);
extern uint64_t    stub_shadow_opt_ieee(void);
extern void        stub_shadow_set(uint64_t ieee, const char* key, uint8_t vt, int32_t iv, const char* sv);

static int s_failures = 0;
#define CHECK(cond, msg) do {                                         \
    if (cond) { printf("PASS: %s\n", msg); }                          \
    else      { printf("FAIL: %s\n", msg); s_failures++; }            \
} while (0)

static constexpr uint64_t kIeee  = 0xAABBCCDDEEFF0001ULL;
static constexpr uint64_t kOther = 0x1122334455667788ULL;

static ParseResult pr(const char* dsl) {
    ParsedRule r{};
    return dsl_parse(dsl, 1, &r);
}

static void publish_attr_ieee(uint64_t ieee, const char* key, uint8_t vt, int32_t v) {
    Event ev{};
    ev.type = EventType::ZCL_ATTR;
    auto& ze = *reinterpret_cast<ZclAttrEvent*>(ev.data);
    ze.ieee = ieee;
    ze.val_type = vt;
    std::strncpy(ze.key, key, ATTR_KEY_MAX - 1);
    ze.key[ATTR_KEY_MAX - 1] = '\0';
    ze.int_val = v;
    event_bus_publish(ev);
}
static void drain_attr() { for (int i = 0; i < 8; i++) if (event_bus_drain(EventType::ZCL_ATTR, 0) == 0) break; }

static uint16_t add(const char* name, const char* dsl) {
    uint16_t id = 0;
    if (!simple_rules_add(name, dsl, &id)) return 0;
    return id;
}

int main() {
    // ── A. Top-level structure / ParseResult paths ───────────────────────
    CHECK(pr("ON x#a=1 DO log m ENDON") == ParseResult::OK, "well-formed rule parses OK");
    CHECK(pr("   ON x#a=1 DO log m ENDON") == ParseResult::OK, "leading whitespace tolerated");
    CHECK(pr("log m ENDON")        == ParseResult::ERR_NO_ON,  "missing ON → ERR_NO_ON");
    CHECK(pr("OFF x DO log m ENDON") == ParseResult::ERR_NO_ON, "wrong keyword → ERR_NO_ON");
    CHECK(pr("ONx DO log m ENDON")  == ParseResult::ERR_NO_ON,  "ON without trailing space → ERR_NO_ON");
    CHECK(pr("")                    == ParseResult::ERR_NO_ON,  "empty string → ERR_NO_ON");
    CHECK(pr("ON x#a=1 log m ENDON") == ParseResult::ERR_NO_DO, "missing DO → ERR_NO_DO");
    CHECK(pr("ON x#a=1 DOlog m ENDON") == ParseResult::ERR_NO_DO, "DO without trailing space → ERR_NO_DO");
    CHECK(pr("ON x#a=1 DO log m")    == ParseResult::ERR_NO_ENDON, "missing ENDON → ERR_NO_ENDON");
    {
        std::string big = "ON " + std::string(130, 'd') + "#a=1 DO log m ENDON";
        CHECK(pr(big.c_str()) == ParseResult::ERR_BAD_TRIGGER, "trigger ≥128 bytes → ERR_BAD_TRIGGER");
    }

    // ── B. Field-length limits ───────────────────────────────────────────
    CHECK(pr("ON dev#allow_the_use_of_an_external_temperature_sensor=1 DO log m ENDON") == ParseResult::OK,
          "attr_key of 47 chars (z2m's longest) accepted");
    CHECK(pr(("ON dev#" + std::string(48, 'k') + "=1 DO log m ENDON").c_str()) != ParseResult::OK,
          "attr_key of 48 chars (>max 47) rejected");
    CHECK(pr(("ON dev#action=\"" + std::string(95, 's') + "\" DO log m ENDON").c_str()) == ParseResult::OK,
          "string value of 95 chars accepted");
    CHECK(pr(("ON dev#action=\"" + std::string(96, 's') + "\" DO log m ENDON").c_str()) != ParseResult::OK,
          "string value of 96 chars (>max 95) rejected");
    CHECK(pr(("ON Event#" + std::string(63, 'e') + " DO log m ENDON").c_str()) == ParseResult::OK,
          "trigger key of 63 chars accepted");
    CHECK(pr(("ON Event#" + std::string(64, 'e') + " DO log m ENDON").c_str()) != ParseResult::OK,
          "trigger key of 64 chars (>max 63) rejected");
    // Action fields: a 47-char attr key fits (z2m's longest); 48 is refused with a message
    // instead of being cut so its tail becomes the value (the old silent
    // mis-parse of `zigbee.set valve current_heating_setpoint 21.5`).
    CHECK(pr("ON dev#a=1 DO zigbee.set lamp current_heating_setpoint 21.5 ENDON") == ParseResult::OK,
          "zigbee.set with a 24-char key parses");
    CHECK(pr("ON dev#a=1 DO zigbee.set lamp allow_the_use_of_an_external_temperature_sensor 1 ENDON") == ParseResult::OK,
          "zigbee.set attr key of 47 chars accepted");
    CHECK(pr(("ON dev#a=1 DO zigbee.set lamp " + std::string(48, 'k') + " 1 ENDON").c_str()) == ParseResult::ERR_BAD_ACTION,
          "zigbee.set attr key of 48 chars (>max 47) rejected");
    CHECK(pr(("ON dev#a=1 DO zigbee.toggle " + std::string(32, 'd') + " state ENDON").c_str()) == ParseResult::ERR_BAD_ACTION,
          "zigbee.toggle device ref of 32 chars (>max 31) rejected");
    CHECK(pr(("ON dev#a=1 DO zigbee.set lamp state " + std::string(95, '9') + " ENDON").c_str()) == ParseResult::OK,
          "zigbee.set value of 95 chars accepted");
    CHECK(pr(("ON dev#a=1 DO zigbee.set lamp state " + std::string(96, '9') + " ENDON").c_str()) == ParseResult::ERR_BAD_ACTION,
          "zigbee.set value of 96 chars (>max 95) rejected");
    CHECK(pr(("ON dev#a=1 DO publish " + std::string(31, 't') + " on ENDON").c_str()) == ParseResult::OK,
          "publish topic of 31 chars accepted");
    CHECK(pr(("ON dev#a=1 DO publish " + std::string(32, 't') + " on ENDON").c_str()) == ParseResult::ERR_BAD_ACTION,
          "publish topic of 32 chars (>max 31) rejected");
    CHECK(pr(("ON dev#a=1 DO publish home/x " + std::string(47, 'p') + " ENDON").c_str()) == ParseResult::OK,
          "publish payload of 47 chars accepted (it shares the key's field)");
    CHECK(pr(("ON dev#a=1 DO publish home/x " + std::string(48, 'p') + " ENDON").c_str()) == ParseResult::ERR_BAD_ACTION,
          "publish payload of 48 chars (>max 47) rejected");
    CHECK(pr(("ON dev#a=1 DO event " + std::string(32, 'e') + " ENDON").c_str()) == ParseResult::ERR_BAD_ACTION,
          "event name of 32 chars (>max 31) rejected");
    CHECK(pr(("ON dev#a=1 DO script.run " + std::string(32, 's') + " ENDON").c_str()) == ParseResult::ERR_BAD_ACTION,
          "script.run name of 32 chars (>max 31) rejected");
    CHECK(pr(("ON dev#a=1 DO script.run \"" + std::string(31, 's') + "\" ENDON").c_str()) == ParseResult::OK,
          "quoted script name of 31 chars accepted");
    CHECK(pr(("ON dev#a=1 DO log " + std::string(60, 'm') + " ENDON").c_str()) == ParseResult::OK,
          "a long log message still parses (cut, not refused: display only)");

    // The key holds MQTT topics too; real ones are long (the old 19-char cap
    // rejected every "<root>/devices/..." topic the cookbook showed).
    CHECK(pr("ON Mqtt#zhac/bedroom_light/brightness/set DO zigbee.set lamp brightness %value% ENDON")
              == ParseResult::OK,
          "a 36-char MQTT topic trigger is accepted");
    {
        // Action arg0 is 32 B. A longer device name used to be cut to 31
        // silently -- naming some other or no device; it is refused now.
        ParsedRule r{};
        std::string dsl = "ON x#a=1 DO zigbee.set " + std::string(40, 'A') + " state 1 ENDON";
        CHECK(dsl_parse(dsl.c_str(), 1, &r) == ParseResult::ERR_BAD_ACTION &&
              std::strstr(dsl_last_error(), "too long") != nullptr,
              "over-long action device ref is rejected with 'too long'");
    }

    // ── C. Trigger-type structural parse (inspect the public ParsedRule) ─
    {
        ParsedRule r{};
        CHECK(dsl_parse("ON lamp#state=1 DO log m ENDON", 1, &r) == ParseResult::OK &&
              r.trigger.type == TriggerType::DEVICE_ATTR &&
              strcmp(r.trigger.attr_key, "state") == 0 &&
              strcmp(r.trigger.device_name, "lamp") == 0 &&
              r.trigger.op == CondOp::EQ && r.trigger.int_val == 1,
              "DEVICE_ATTR: attr_key + device_name + op + value populated");

        CHECK(dsl_parse("ON System#Boot DO log m ENDON", 1, &r) == ParseResult::OK &&
              r.trigger.type == TriggerType::BOOT, "System#Boot → TriggerType::BOOT");

        CHECK(dsl_parse("ON Time#Cron=0 0 * * * DO log m ENDON", 1, &r) == ParseResult::OK &&
              r.trigger.type == TriggerType::TIME_CRON &&
              strcmp(r.trigger.key, "0 0 * * *") == 0,
              "Time#Cron= → TIME_CRON with the expression as key");

        CHECK(dsl_parse("ON Event#dusk DO log m ENDON", 1, &r) == ParseResult::OK &&
              r.trigger.type == TriggerType::EVENT && strcmp(r.trigger.key, "dusk") == 0,
              "Event#<name> → EVENT with name as key");

        CHECK(dsl_parse("ON Rules#Timer=3 DO log m ENDON", 1, &r) == ParseResult::OK &&
              r.trigger.type == TriggerType::TIMER && strcmp(r.trigger.key, "3") == 0,
              "Rules#Timer=<n> → TIMER with index as key");

        CHECK(dsl_parse("ON Mqtt#home/sun DO log m ENDON", 1, &r) == ParseResult::OK &&
              r.trigger.type == TriggerType::MQTT_TOPIC && strcmp(r.trigger.key, "home/sun") == 0,
              "Mqtt#<topic> → MQTT_TOPIC with topic as key");
    }

    // ── D. Friendly-name → IEEE resolution (behavioural) ─────────────────
    event_bus_init();
    simple_rules_init();
    ZapDevice dev{};
    dev.ieee_addr = kIeee;
    dev.nwk_addr  = 0x1274;
    dev.endpoints[0] = 1; dev.endpoint_count = 1;
    std::strncpy(dev.friendly_name, "lamp", sizeof(dev.friendly_name) - 1);
    std::strncpy(dev.model_id, "TS0503B", sizeof(dev.model_id) - 1);
    stub_pool_seed(&dev);

    {
        uint16_t id = add("d1", "ON lamp#state=1 DO zigbee.set lamp brightness 9 ENDON");
        stub_shadow_opt_reset();
        publish_attr_ieee(kIeee, "state", VAL_INT, 1); drain_attr();
        CHECK(stub_shadow_opt_count() == 1, "resolved friendly name: matching IEEE fires");
        stub_shadow_opt_reset();
        publish_attr_ieee(kOther, "state", VAL_INT, 1); drain_attr();
        CHECK(stub_shadow_opt_count() == 0, "resolved friendly name: a different IEEE is filtered");
        simple_rules_delete(id);

        // CODEX H-03: a name not in the pool stays unresolved → INERT. It must
        // NOT match every device — otherwise a typo'd/renamed/unpaired device
        // name silently actuates an unrelated device.
        id = add("d2", "ON ghostdev#state=1 DO zigbee.set lamp brightness 9 ENDON");
        stub_shadow_opt_reset();
        publish_attr_ieee(kOther, "state", VAL_INT, 1); drain_attr();
        CHECK(stub_shadow_opt_count() == 0, "unresolved friendly name is inert (not a wildcard)");
        simple_rules_delete(id);

        // A friendly name may use the whole ZapDevice::friendly_name (29 chars).
        // The trigger used to keep only 19, so "Living room ceiling light one"
        // never resolved and the rule sat inert with no error.
        ZapDevice longdev{};
        longdev.ieee_addr = kOther;
        longdev.nwk_addr  = 0x2201;
        longdev.endpoints[0] = 1; longdev.endpoint_count = 1;
        std::snprintf(longdev.friendly_name, sizeof(longdev.friendly_name), "%s",
                      "Living room ceiling light one");
        stub_pool_seed(&longdev);
        id = add("d3", "ON Living room ceiling light one#state=1 DO zigbee.set lamp brightness 9 ENDON");
        stub_shadow_opt_reset();
        publish_attr_ieee(kOther, "state", VAL_INT, 1); drain_attr();
        CHECK(id != 0 && stub_shadow_opt_count() == 1, "29-char friendly name in a trigger resolves and fires");
        simple_rules_delete(id);
        // One longer can never match a device, so it is an error, not a dead rule.
        CHECK(pr(("ON " + std::string(30, 'n') + "#state=1 DO log m ENDON").c_str()) != ParseResult::OK,
              "trigger friendly name longer than a device name (30) rejected");

        // A removed device keeps its name and its pool slot (zap_dev_is_removed), and the hub page no longer lists
        // it: a rule by name finds the live device of that name, also when the removed one comes first in the pool.
        constexpr uint64_t kGone = 0x0101010101010101ULL, kLive = 0x0202020202020202ULL;
        ZapDevice gone{};
        gone.ieee_addr = kGone;
        gone.nwk_addr  = 0x3301;
        gone.endpoints[0] = 1; gone.endpoint_count = 1;
        std::snprintf(gone.friendly_name, sizeof(gone.friendly_name), "%s", "twin");
        ZapDevice live = gone;
        live.ieee_addr = kLive;
        live.nwk_addr  = 0x3302;
        zap_dev_mark_removed(&gone);
        stub_pool_seed(&gone);
        stub_pool_seed(&live);
        id = add("d4", "ON twin#state=1 DO zigbee.set lamp brightness 9 ENDON");
        stub_shadow_opt_reset();
        publish_attr_ieee(kLive, "state", VAL_INT, 1); drain_attr();
        CHECK(stub_shadow_opt_count() == 1, "a trigger by name resolves to the live device, not a removed one of that name");
        simple_rules_delete(id);
        id = add("d5", "ON lamp#state=1 DO zigbee.set twin brightness 9 ENDON");
        stub_shadow_opt_reset();
        publish_attr_ieee(kIeee, "state", VAL_INT, 1); drain_attr();
        CHECK(stub_shadow_opt_count() == 1 && stub_shadow_opt_ieee() == kLive, "zigbee.set by name goes to the live device");
        simple_rules_delete(id);
        stub_shadow_set(kLive, "state", VAL_BOOL, 1, nullptr);
        id = add("d6", "ON lamp#state=1 DO zigbee.toggle twin state ENDON");
        stub_shadow_opt_reset();
        publish_attr_ieee(kIeee, "state", VAL_INT, 1); drain_attr();
        CHECK(stub_shadow_opt_count() == 1 && stub_shadow_opt_ieee() == kLive, "zigbee.toggle by name goes to the live device");
        simple_rules_delete(id);
    }

    // ── E. Tier-2 value expressions (parse level) ─────────────────────────
    {
        ParsedRule r{};
        CHECK(dsl_parse("ON x#a=1 DO zigbee.set lamp state !%value% ENDON", 1, &r) == ParseResult::OK &&
              r.actions[0].has_expr,
              "!%value% compiles as a value expression");
        CHECK(dsl_parse("ON x#a=1 DO zigbee.set lamp brightness (%value%*10)/3+5 ENDON", 1, &r) == ParseResult::OK &&
              r.actions[0].has_expr,
              "parenthesised expression accepted");
        CHECK(dsl_parse("ON x#a=1 DO zigbee.set lamp brightness ( %value% * 10 ) / 3 + 5 ENDON", 1, &r) == ParseResult::OK &&
              r.actions[0].has_expr,
              "expression with spaces spans the whole value tail");
        // Compat: literal + bare passthrough stay on the legacy path.
        CHECK(dsl_parse("ON x#a=1 DO zigbee.set lamp state 1 ENDON", 1, &r) == ParseResult::OK &&
              !r.actions[0].has_expr && strcmp(r.actions[0].arg2, "1") == 0,
              "literal value unchanged (no expression)");
        CHECK(dsl_parse("ON x#a=1 DO zigbee.set lamp state %value% ENDON", 1, &r) == ParseResult::OK &&
              !r.actions[0].has_expr && strcmp(r.actions[0].arg2, "%value%") == 0,
              "bare %value% passthrough unchanged");
        // publish payload gets the same treatment.
        CHECK(dsl_parse("ON x#a=1 DO publish home/x %value%*2 ENDON", 1, &r) == ParseResult::OK &&
              r.actions[0].has_expr,
              "publish payload expression compiles");
        CHECK(dsl_parse("ON x#a=1 DO publish home/x hello ENDON", 1, &r) == ParseResult::OK &&
              !r.actions[0].has_expr && strcmp(r.actions[0].arg1, "hello") == 0,
              "publish literal payload unchanged");
        // Rejects surface at rule-add.
        CHECK(dsl_parse("ON x#a=1 DO zigbee.set lamp state %value%/0 ENDON", 1, &r) != ParseResult::OK,
              "literal /0 expression rejected at add");
        CHECK(dsl_parse("ON x#a=1 DO zigbee.set lamp state %value%) ENDON", 1, &r) != ParseResult::OK,
              "malformed expression rejected at add");
        {
            std::string big = "ON x#a=1 DO zigbee.set lamp state %value%+" +
                              std::string(48, '1') + " ENDON";
            CHECK(dsl_parse(big.c_str(), 1, &r) != ParseResult::OK,
                  "over-long value expression rejected at add");
        }
    }

    // ── F. rgb( … ) is ONE value token (light colour values, L1-T2) ───────
    {
        ParsedRule r{};
        CHECK(dsl_parse("ON Time#Cron=0 0 20 * * * DO zigbee.set strip color rgb( 255 , 180 , 0 ) ENDON", 1, &r) == ParseResult::OK &&
              r.action_count == 1 && r.actions[0].type == ActionType::ZIGBEE_SET &&
              strcmp(r.actions[0].arg0, "strip") == 0 && strcmp(r.actions[0].arg1, "color") == 0 &&
              strcmp(r.actions[0].arg2, "rgb(255,180,0)") == 0 && !r.actions[0].has_expr,
              "rgb( 255 , 180 , 0 ) is stored as rgb(255,180,0), one action");
        CHECK(dsl_parse("ON Time#Cron=0 0 20 * * * DO zigbee.set strip color rgb(255,180,0) ENDON", 1, &r) == ParseResult::OK &&
              strcmp(r.actions[0].arg2, "rgb(255,180,0)") == 0,
              "rgb(255,180,0) without spaces gives the same value");
        CHECK(dsl_parse("ON x#a=1 DO zigbee.set strip color RGB(\t1 , 2,3 ) ENDON", 1, &r) == ParseResult::OK &&
              strcmp(r.actions[0].arg2, "RGB(1,2,3)") == 0,
              "RGB( is matched in any case; tabs go too");
        CHECK(dsl_parse("ON x#a=1 DO zigbee.set strip color rgb(255,180,0) ; zigbee.set strip brightness 80 ENDON", 1, &r) == ParseResult::OK &&
              r.action_count == 2 && strcmp(r.actions[0].arg2, "rgb(255,180,0)") == 0 &&
              strcmp(r.actions[1].arg1, "brightness") == 0 && strcmp(r.actions[1].arg2, "80") == 0,
              "rgb(…) ; next action: two actions");
        CHECK(dsl_parse("ON x#a=1 DO zigbee.set strip color_temp warm ENDON", 1, &r) == ParseResult::OK &&
              strcmp(r.actions[0].arg2, "warm") == 0 && !r.actions[0].has_expr,
              "color_temp warm: the plain token path, unchanged");
        // %value% inside rgb( ) is refused, not sent and not compiled.
        CHECK(dsl_parse("ON x#a=1 DO zigbee.set strip color rgb(%value%,0,0) ENDON", 1, &r) == ParseResult::ERR_BAD_ACTION &&
              strstr(dsl_last_error(), "rgb()") != nullptr,
              "%value% inside rgb( ) is rejected with an error naming rgb()");
        CHECK(dsl_parse("ON x#a=1 DO zigbee.set strip color rgb(1, %value% ,0) ENDON", 1, &r) == ParseResult::ERR_BAD_ACTION &&
              strstr(dsl_last_error(), "rgb()") != nullptr,
              "%value% with spaces inside rgb( ) is rejected too");
        // A missing ')' is an error, not a value.
        CHECK(dsl_parse("ON x#a=1 DO zigbee.set strip color rgb(255,180,0 ENDON", 1, &r) == ParseResult::ERR_BAD_ACTION &&
              strstr(dsl_last_error(), "rgb()") != nullptr,
              "rgb( without ')' is rejected");
        // The value limit counts the stored text (spaces removed): 95 fits, 96 does not.
        {
            const std::string fits = "ON x#a=1 DO zigbee.set strip color rgb( " + std::string(88, '1') + " , 2 ) ENDON";
            CHECK(dsl_parse(fits.c_str(), 1, &r) == ParseResult::OK && strlen(r.actions[0].arg2) == 95,
                  "rgb( value of 95 stored characters accepted (spaces not counted)");
            const std::string over = "ON x#a=1 DO zigbee.set strip color rgb(" + std::string(89, '1') + ",2) ENDON";
            CHECK(dsl_parse(over.c_str(), 1, &r) == ParseResult::ERR_BAD_ACTION &&
                  strstr(dsl_last_error(), "value too long (max 95)") != nullptr,
                  "rgb( value of 96 stored characters is refused with 'value too long (max 95)'");
        }
    }

    printf("%s (%d failure%s)\n", s_failures ? "FAILED" : "OK",
           s_failures, s_failures == 1 ? "" : "s");
    return s_failures ? 1 : 0;
}
