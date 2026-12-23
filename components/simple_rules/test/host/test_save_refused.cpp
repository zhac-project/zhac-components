// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// simple_rules_add / _update / _enable / _delete answer for the flash write: refused means false with a reason in
// dsl_last_error(), a new rule is taken back, any other change stays in effect. The wait holds no lock.
#include "simple_rules.h"
#include "rule_store.h"
#include "event_bus.h"

#include <cstdio>
#include <cstring>
#include <string>

extern void     stub_rule_store_reset(void);
extern uint16_t stub_rule_store_count(void);
extern void     stub_rule_store_refuse(bool refuse);
extern int      stub_rule_store_locked_waits(void);
extern int      stub_rule_store_unlocked_io(void);
extern void     stub_rule_store_during_wait(void (*cb)(uint16_t rule_id));

static int s_failures = 0;
#define CHECK(cond, msg) do {                                         \
    if (cond) { printf("PASS: %s\n", msg); }                          \
    else      { printf("FAIL: %s\n", msg); s_failures++; }            \
} while (0)

static std::string s_events;   // RULE_CHANGED since the last look: A(dded) U(pdated) D(eleted)
static std::string events() {
    event_bus_drain(EventType::RULE_CHANGED, 0);
    std::string e;
    e.swap(s_events);
    return e;
}
static int active() { static SimpleRuleStatus st[64]; return simple_rules_status(st, 64); }
static bool stored(uint16_t id, const char* text, int enabled) {
    RuleSlot s{};
    return rule_store_load(id, &s) && !strcmp(reinterpret_cast<const char*>(s.src), text) && s.enabled == enabled;
}
static bool told(const char* part) { return strstr(dsl_last_error(), part) != nullptr; }

static const char* const kA = "ON Event#go DO log a ENDON";
static const char* const kB = "ON Event#go DO log b ENDON";

int main() {
    event_bus_init();
    stub_rule_store_reset();
    simple_rules_init();
    event_bus_subscribe(EventType::RULE_CHANGED, [](const Event& e) {
        RuleChangedEvent c{};
        memcpy(&c, e.data, sizeof(c));
        s_events += c.change == RULE_CHANGE_ADDED ? 'A' : c.change == RULE_CHANGE_DELETED ? 'D' : 'U';
    });

    uint16_t id = 0;
    CHECK(simple_rules_add("kept", kA, &id) && id == 1 && events() == "A", "a saved rule is added");

    // ── add ──
    stub_rule_store_refuse(true);
    uint16_t no = 0;
    CHECK(!simple_rules_add("lost", kB, &no) && no == 0, "add: a refused write is not \"saved\"");
    CHECK(told("ot saved") && told("not added"), "add: the reason says so");
    CHECK(active() == 1 && stub_rule_store_count() == 1 && !simple_rules_run_now(2), "add: the rule is not there");
    const std::string e = events();
    CHECK(e.empty() || e == "AD", "add: no page is left with the row");
    simple_rules_reload();
    CHECK(active() == 1, "add: nor does a reload bring it back");

    // ── update / enable / delete: the change stays ──
    CHECK(!simple_rules_update(id, "kept", kB) && told("ot saved") && told("restart"), "update: refused, and says until when it works");
    CHECK(stored(id, kB, 1) && active() == 1 && events() == "U", "update: the new text is in effect and on the pages");
    CHECK(!simple_rules_enable(id, false) && told("ot saved") && told("restart"), "enable: refused");
    CHECK(stored(id, kB, 0) && events() == "U", "enable: the rule is Off meanwhile");
    dsl_set_last_error(nullptr);
    CHECK(!simple_rules_delete(id) && told("ot saved") && told("restart"), "delete: refused");
    CHECK(active() == 0 && events() == "D", "delete: the rule is gone meanwhile");
    stub_rule_store_refuse(false);

    // ── not found ──
    dsl_set_last_error(nullptr);
    CHECK(!simple_rules_delete(77) && !strcmp(dsl_last_error(), "rule not found"), "delete of an unknown rule names the reason");
    dsl_set_last_error(nullptr);
    CHECK(!simple_rules_enable(77, true) && !strcmp(dsl_last_error(), "rule not found"), "enable too");
    dsl_set_last_error(nullptr);
    CHECK(!simple_rules_update(77, "", kA) && !strcmp(dsl_last_error(), "rule not found"), "update too");
    CHECK(events().empty(), "and nothing is announced");

    // ── another task during the wait ──
    CHECK(simple_rules_add("next", kA, &id) && events() == "A", "a rule after all that");
    stub_rule_store_during_wait([](uint16_t) { simple_rules_reload(); });
    uint16_t id2 = 0;
    CHECK(simple_rules_add("two", kB, &id2) && active() == 2, "a reload during the wait: the rule is there once");
    events();
    stub_rule_store_refuse(true);
    stub_rule_store_during_wait([](uint16_t) { simple_rules_reload(); });
    CHECK(!simple_rules_add("three", kB, &no) && active() == 2 && stub_rule_store_count() == 2,
          "a reload during a refused one: taken back all the same");
    events();
    stub_rule_store_refuse(false);
    stub_rule_store_during_wait([](uint16_t rid) { simple_rules_delete(rid); });
    simple_rules_add("four", kB, &no);
    CHECK(active() == 2 && events() == "AD", "deleted during its own add: gone, and the last word is \"deleted\"");

    const int before = stub_rule_store_unlocked_io();
    simple_rules_delete(id2);
    CHECK(stub_rule_store_unlocked_io() == before, "delete touches the store only under the engine lock");
    CHECK(stub_rule_store_locked_waits() == 0, "no wait was made under a lock");

    printf("%s (%d failure%s)\n", s_failures ? "FAILED" : "OK", s_failures, s_failures == 1 ? "" : "s");
    return s_failures ? 1 : 0;
}
