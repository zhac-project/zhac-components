// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// rule.check (spec 2026-10-05 §3.3): simple_rules_check parses like a save and stores nothing. The parser
// names field errors but leaves structural ones (no ON / DO / ENDON) unnamed and keeps the previous
// message, so a check could answer a stale reason; the check names them.
#include "simple_rules.h"
#include "rule_store.h"
#include "event_bus.h"

#include <cstdio>
#include <cstring>
#include <string>

extern void     stub_rule_store_reset(void);
extern uint16_t stub_rule_store_count(void);

static int s_failures = 0;
#define CHECK(cond, msg) do {                                         \
    if (cond) { printf("PASS: %s\n", msg); }                          \
    else      { printf("FAIL: %s\n", msg); s_failures++; }            \
} while (0)

static int s_changed = 0;

int main() {
    event_bus_init();
    stub_rule_store_reset();
    CHECK(simple_rules_init(), "init: every subscription and the cron task started");
    event_bus_subscribe(EventType::RULE_CHANGED, [](const Event&) { s_changed++; });

    char err[96];
    CHECK(simple_rules_check("ON Event#go DO log x ENDON", err, sizeof err) && err[0] == '\0',
          "a valid rule passes, with no message");

    CHECK(!simple_rules_check("ON dev#temperature>99999999999.5 DO log x ENDON", err, sizeof err)
              && std::strstr(err, "out of range") != nullptr,
          "a field error comes back in the parser's own words");

    // Right after a failure with a message: a structural error must not repeat "out of range".
    CHECK(!simple_rules_check("ON Event#go DO log x", err, sizeof err) && std::strcmp(err, "missing ENDON") == 0,
          "a missing ENDON is named, not the previous error");
    CHECK(!simple_rules_check("log x ENDON", err, sizeof err) && std::strcmp(err, "rule must start with ON") == 0,
          "a missing ON is named");
    CHECK(!simple_rules_check("ON Event#go log x ENDON", err, sizeof err) && std::strcmp(err, "missing DO") == 0,
          "a missing DO is named");
    CHECK(!simple_rules_check("ON rrs#a=x\"y DO log x ENDON", err, sizeof err)
              && std::strcmp(err, "invalid numeric literal 'x\"y'") == 0,
          "a quote in the user's literal comes back as it was typed");

    std::string pad = "ON Event#go DO log x ENDON" + std::string(473, ' ');   // 499 bytes
    CHECK(pad.size() == 499 && simple_rules_check(pad.c_str(), err, sizeof err), "499 bytes is fine");
    pad += ' ';                                                                 // 500 bytes
    CHECK(!simple_rules_check(pad.c_str(), err, sizeof err)
              && std::strcmp(err, "rule DSL too long (max 499 bytes)") == 0,
          "500 bytes is refused before parsing");

    CHECK(!simple_rules_check(nullptr, err, sizeof err) && std::strcmp(err, "rule must start with ON") == 0,
          "no text at all is a parse failure, not a crash");

    // What would be stored and then never run, or run as something else, is refused with a reason.
    struct { const char* dsl; const char* says; } const refused[] = {
        {"ON Time#Cron=0 0 8 * * 7 DO log x ENDON",                     "Sunday is 0"},
        {"ON Time#Cron=0 0 8 * * MON DO log x ENDON",                   "bad schedule"},
        {"ON Time#Cron=0 0 25 * * * DO log x ENDON",                    "bad schedule"},
        {"ON Time#Cron=@daily DO log x ENDON",                          "bad schedule"},
        {"ON Time#Cron= DO log x ENDON",                                "bad schedule"},
        {"ON Rules#Timer=9 DO log x ENDON",                             "1-8"},
        {"ON Rules#Timer=0 DO log x ENDON",                             "1-8"},
        {"ON Rules#Timer=one DO log x ENDON",                           "1-8"},
        {"ON Rules#Timer=1x DO log x ENDON",                            "1-8"},
        {"ON Event#go DO timer 9 1000 ENDON",                           "1-8"},
        {"ON Event#go DO timer 1 5m ENDON",                             "milliseconds"},
        {"ON Event#go DO timer 1 -5 ENDON",                             "milliseconds"},
        {"ON Event#go DO timer 1 4294967296 ENDON",                     "milliseconds"},
        {"ON Event#go DO timer 1 ENDON",                                "milliseconds"},
        {"ON Event#go DO log x ENDON ON Event#b DO log y ENDON",        "one rule per entry"},
        {"ON Event#go DO log x ENDON\nON Event#b DO log y ENDON",       "one rule per entry"},
        {"ON Event#go DO log x ENDON # a note",                         "one rule per entry"},
        {"ON Event#go DO zigbee.set living room lamp state 1 ENDON",    "'state'"},
        {"ON Event#go DO zigbee.set lamp color rgb(1,2,3) now ENDON",   "'now'"},
        {"ON Event#go DO zigbee.toggle living room state ENDON",        "'state'"},
        {"ON Event#go DO publish home/alert front door open ENDON",     "'door'"},
        {"ON Event#go DO event two words ENDON",                        "'words'"},
        {"ON Event#go DO timer 1 1000 ms ENDON",                        "'ms'"},
        {"ON Event#go DO script.run hall light ENDON",                  "'light'"},
        {"ON Event#go DO script.run \"hall\" light ENDON",              "'light'"},
        {"ON Event#go DO gpio.set relay on now ENDON",                  "'now'"},
        {"ON Event#go DO log x ; event two words ; log y ENDON",        "'words'"},
        {"ON Event# DO log x ENDON",                                    "name missing"},
        {"ON Event#   DO log x ENDON",                                  "name missing"},
        {"ON Mqtt# DO log x ENDON",                                     "name missing"},
        {"ON Event#go DO event  ENDON",                                 "event: name missing"},
        {"ON Event#go DO zigbee.set lamp state ENDON",                  "value missing"},
        {"ON Event#go DO zigbee.set lamp ENDON",                        "value missing"},
        {"ON Event#go DO publish  ENDON",                               "topic missing"},
        {"ON door#contact=1x DO log x ENDON",                           "'x'"},
        {"ON room#temperature>25 C DO log x ENDON",                     "'C'"},
        {"ON lamp#state=\"ON\" now DO log x ENDON",                     "'now'"},
        // A long word is cut between characters: 23 bytes would end inside the twelfth two-byte letter.
        {"ON Event#go DO event a \u0434\u0434\u0434\u0434\u0434\u0434\u0434\u0434\u0434\u0434\u0434\u0434\u0434 ENDON",
         "'\u0434\u0434\u0434\u0434\u0434\u0434\u0434\u0434\u0434\u0434\u0434'"},
    };
    for (const auto& c : refused) {
        uint16_t rid = 0;
        const bool checked = simple_rules_check(c.dsl, err, sizeof err);
        const bool said = std::strstr(err, c.says) != nullptr;
        const bool added = simple_rules_add("r", c.dsl, &rid);
        if (!said) printf("  '%s' said '%s'\n", c.dsl, err);
        CHECK(!checked && said && !added, c.dsl);
    }
    static const char* const taken[] = {
        "ON Time#Cron=0 0 7 * * 1-5 DO log x ENDON",
        "ON Time#Cron=30 22 * * 0 DO log x ENDON",
        "ON Time#Cron=0 30 22 * * *  DO log x ENDON",
        "ON Rules#Timer=8 DO timer 8 0 ENDON",
        "ON Rules#Timer=1  DO timer 1 4294967295 ENDON",
        "ON Rules#Timer=1            DO log x                    ENDON",   // columns lined up, as in the docs
        "ON Event#go DO log many words are fine here   ENDON  \n",
        "ON Event#go DO zigbee.set lamp color rgb( 1 , 2 , 3 ) ; event a  ; publish t/x %value% / 4 ENDON",
        "ON Event#go DO script.run \"hall\"  ; zigbee.toggle lamp state  ENDON",
        "ON Living room door#contact=1 DO zigbee.set lamp state 1  \n ENDON",
        "ON Event#go DO timer 1 5000\nENDON",
        "ON Event#go DO timer 1 5000\tENDON",
        "ON Rules#Timer= 1 DO log x ENDON",
        "ON Event#go DO publish home/alert ENDON",   // an empty payload clears a retained topic
        "ON room#temperature > 25.5 DO log x ENDON",
        "ON lamp#state = \"ON\"  DO log x ENDON",
    };
    for (const char* dsl : taken) {
        const bool ok = simple_rules_check(dsl, err, sizeof err);
        if (!ok) printf("  '%s' said '%s'\n", dsl, err);
        CHECK(ok, dsl);
    }
    // Spaces around a name are not part of it: such a rule used to be saved and never fire.
    struct { const char* dsl; TriggerType type; const char* name; CondOp op; int32_t val; } const spaced[] = {
        {"ON motion#occupancy        DO log x ENDON",    TriggerType::DEVICE_ATTR,    "occupancy",   CondOp::ANY, 0},
        {"ON door#contact = 1 DO log x ENDON",           TriggerType::DEVICE_ATTR,    "contact",     CondOp::EQ,  1},
        {"ON room# temperature > 25 DO log x ENDON",     TriggerType::DEVICE_ATTR,    "temperature", CondOp::GT,  25},
        {"ON Event# presence     DO log x ENDON",        TriggerType::EVENT,          "presence",    CondOp::ANY, 0},
        {"ON Mqtt#a/b \t DO log x ENDON",                TriggerType::MQTT_TOPIC,     "a/b",         CondOp::ANY, 0},
        {"ON Rules#Timer=1    DO log x ENDON",           TriggerType::TIMER,          "1",           CondOp::ANY, 0},
        {"ON Time#Cron=0 0 7 * * *   DO log x ENDON",    TriggerType::TIME_CRON,      "0 0 7 * * *", CondOp::ANY, 0},
    };
    for (const auto& c : spaced) {
        ParsedRule pr{};
        const bool ok = dsl_parse(c.dsl, 1, &pr) == ParseResult::OK;
        const RuleTrigger& t = pr.trigger;
        const char* name = c.type == TriggerType::DEVICE_ATTR ? t.attr_key : t.key;
        CHECK(ok && t.type == c.type && std::strcmp(name, c.name) == 0 && t.op == c.op && t.int_val == c.val, c.dsl);
    }
    {   // a line break or a tab between words is a space too
        ParsedRule pr{};
        CHECK(dsl_parse("ON Event#go DO event done\nENDON", 1, &pr) == ParseResult::OK && std::strcmp(pr.actions[0].arg0, "done") == 0,
              "a line break is not part of an event's name");
        CHECK(dsl_parse("ON Event#go DO zigbee.set\tlamp\tstate\t1 ;\n log a b\nENDON", 1, &pr) == ParseResult::OK &&
                  std::strcmp(pr.actions[0].arg0, "lamp") == 0 && std::strcmp(pr.actions[0].arg1, "state") == 0 &&
                  std::strcmp(pr.actions[0].arg2, "1") == 0 && std::strcmp(pr.actions[1].arg0, "a b") == 0,
              "tabs and line breaks between words");
    }
    // The parser alone, as at boot, still takes a rule an older build stored.
    ParsedRule old{};
    CHECK(dsl_parse("ON Time#Cron=0 0 8 * * 7 DO event two words ENDON and more", 1, &old) == ParseResult::OK,
          "a stored rule keeps loading");

    event_bus_drain(EventType::RULE_CHANGED, 0);
    CHECK(s_changed == 0, "a check publishes no RULE_CHANGED");
    CHECK(stub_rule_store_count() == 0, "a check stores nothing");

    uint16_t id = 0;
    CHECK(!simple_rules_add("r", "ON Event#go DO log x", &id) && std::strcmp(dsl_last_error(), "missing ENDON") == 0,
          "rule.create names a structural error too");
    CHECK(!simple_rules_update(9999, "r", "ON Event#go DO log x ENDON") && std::strcmp(dsl_last_error(), "rule not found") == 0,
          "rule.update of an unknown id says so");
    return s_failures ? 1 : 0;
}
