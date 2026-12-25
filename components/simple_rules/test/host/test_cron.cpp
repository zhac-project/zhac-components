// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Time#Cron rules against a simulated clock, with the real cron_parser. The cron task also runs the actions, so
// a command that waits for the radio keeps it away from the clock for seconds: what came due meanwhile must run.
#include "simple_rules.h"
#include "event_bus.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

static int s_failures = 0;
#define CHECK(cond, msg) do {                                         \
    if (cond) { printf("PASS: %s\n", msg); }                          \
    else      { printf("FAIL: %s\n", msg); s_failures++; }            \
} while (0)

static time_t      s_clock = 0;
static int64_t     s_mono = 0;    // the clock nobody sets
static std::string s_ran;         // the scripts run, in order
static int         s_a_takes = 4;
static uint16_t    s_a_deletes = 0;
static void pass(int s) { s_clock += s; s_mono += s; }
static void tick(time_t now) { s_clock = now; simple_rules_cron_tick(now, s_mono); }
static void on_script(const char* name, const SimpleRulesScriptEvent&) {
    s_ran += name;
    if (strcmp(name, "A") != 0) return;
    pass(s_a_takes);              // a command that waits for the radio
    if (s_a_deletes) simple_rules_delete(s_a_deletes);
    s_a_deletes = 0;
}

// The task's loop: a round, then a second of sleep.
static void run_until(time_t end) {
    while (s_clock < end) {
        simple_rules_cron_tick(s_clock, s_mono);
        pass(1);
    }
}

static uint16_t add(const char* dsl) {
    uint16_t id = 0;
    if (!simple_rules_add("", dsl, &id)) {
        printf("FAIL: add '%s': %s\n", dsl, dsl_last_error());
        s_failures++;
    }
    return id;
}

int main() {
    setenv("TZ", "UTC0", 1);
    tzset();
    event_bus_init();
    simple_rules_init();
    simple_rules_set_script_hook(on_script);

    constexpr time_t kDay = 1798761600;   // 2027-01-01 00:00 UTC
    constexpr time_t kSeven = 7 * 3600;

    // The later rule sits first in the list: the order of the clock counts, not the list's.
    const uint16_t c = add("ON Time#Cron=4 0 7 * * * DO script.run C ENDON");
    const uint16_t b = add("ON Time#Cron=3 0 7 * * * DO script.run B ENDON");
    const uint16_t a = add("ON Time#Cron=0 0 7 * * * DO script.run A ENDON");

    s_clock = kDay + kSeven - 5;
    run_until(kDay + kSeven + 30);
    CHECK(s_ran == "ABC", "rules due while another one's action waits run after it, in the order of the clock");

    s_ran.clear();
    s_clock = kDay + 86400 + kSeven - 5;
    simple_rules_cron_tick(s_clock, s_mono);
    pass(6);                                  // a round late by a few seconds
    run_until(s_clock + 20);
    CHECK(s_ran == "ABC", "a late round loses nothing and runs nothing twice");

    s_ran.clear();
    tick(kDay + 2 * 86400 + kSeven - 3600);
    tick(kDay + 2 * 86400 + kSeven + 10);
    CHECK(s_ran.empty(), "the clock was set an hour ahead: the hour that never passed is not replayed");
    tick(kDay + 2 * 86400 + kSeven + 10);
    CHECK(s_ran.empty(), "the same second twice is one round");

    s_ran.clear();
    tick(kDay + 2 * 86400 + kSeven - 100);   // and back
    s_clock = kDay + 2 * 86400 + kSeven - 99;
    run_until(kDay + 2 * 86400 + kSeven + 30);
    CHECK(s_ran == "ABC", "the clock was set back: rules go on from there");

    s_ran.clear();
    s_clock = kDay + 3 * 86400 + kSeven - 5;
    run_until(kDay + 3 * 86400 + kSeven + 10);
    s_clock -= 13;                             // time sync takes a few seconds back
    run_until(kDay + 3 * 86400 + kSeven + 30);
    CHECK(s_ran == "ABC", "the clock corrected back by seconds: no rule runs twice");

    // A long round is not a clock that was set: what came due in it runs, up to ten minutes back.
    s_ran.clear();
    s_a_takes = 70;
    s_clock = kDay + 6 * 86400 + kSeven - 5;
    run_until(kDay + 6 * 86400 + kSeven + 200);
    CHECK(s_ran == "ABC", "70 s of one rule's action: the rules due meanwhile run after it");
    s_ran.clear();
    s_a_takes = 700;
    s_clock = kDay + 7 * 86400 + kSeven - 5;
    run_until(kDay + 7 * 86400 + kSeven + 900);
    CHECK(s_ran == "A", "over ten minutes: what was due before them is left out");
    s_a_takes = 4;

    // A rule deleted while a round runs: the last rule moves into its place, and still runs.
    s_ran.clear();
    const uint16_t x = add("ON Time#Cron=0 0 8 * * * DO script.run X ENDON");
    const uint16_t z = add("ON Time#Cron=0 0 7 * * * DO script.run Z ENDON");
    s_a_deletes = x;
    s_clock = kDay + 8 * 86400 + kSeven - 5;
    run_until(kDay + 8 * 86400 + kSeven + 30);
    CHECK(s_ran == "AZBC", "a rule deleted by another one's action: the rest of the round runs");
    simple_rules_delete(z);

    // A rule that is due every second runs once in a late round, or its own slow action would make the next
    // round later still.
    simple_rules_delete(a);
    simple_rules_delete(b);
    simple_rules_delete(c);
    add("ON Time#Cron=* * * * * * DO script.run A ENDON");
    s_ran.clear();
    s_clock = kDay + 4 * 86400;
    run_until(s_clock + 50);
    CHECK(s_ran == std::string(10, 'A'), "a rule due every second, 4 s of action: once a round, no pile-up");

    // Everything set to the same second.
    for (int i = 0; i < 20; i++) add("ON Time#Cron=0 0 9 * * * DO script.run N ENDON");
    s_ran.clear();
    tick(kDay + 5 * 86400 + 9 * 3600);
    CHECK(s_ran == "A" + std::string(20, 'N'), "20 rules due in one second: all 20 run");

    printf("%s (%d failure%s)\n", s_failures ? "FAILED" : "OK", s_failures, s_failures == 1 ? "" : "s");
    return s_failures ? 1 : 0;
}
