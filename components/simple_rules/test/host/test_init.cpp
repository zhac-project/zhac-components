// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// simple_rules_init() says whether every event subscription and the cron task started (review 2026-12-16 R13): the
// firmware puts a failure on its status page and fails the post-update health check with it, instead of a log line
// nobody reads while the rules quietly never run.
#include "simple_rules.h"
#include "event_bus.h"

#include <cstdio>

extern void stub_rule_store_reset(void);

static int s_failures = 0;
#define CHECK(cond, msg) do {                                         \
    if (cond) { printf("PASS: %s\n", msg); }                          \
    else      { printf("FAIL: %s\n", msg); s_failures++; }            \
} while (0)

int main() {
    event_bus_init();
    stub_rule_store_reset();
    // Other modules took every ZCL_ATTR slot first (the table holds a few per type).
    while (event_bus_subscribe(EventType::ZCL_ATTR, [](const Event&) {}) != EVENT_SUB_INVALID) {}
    CHECK(!simple_rules_init(), "a subscription refused: init says so");
    printf(s_failures ? "\n%d FAILURE(S)\n" : "\nsimple_rules init OK\n", s_failures);
    return s_failures;
}
