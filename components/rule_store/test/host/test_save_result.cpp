// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Whether a rule reached flash: rule_store_mark_dirty / _mark_delete then rule_store_wait_saved, with the real
// flush task on the stub's simulated clock (stubs/nvs_stub.cpp).
#include "rule_store.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <cstdio>
#include <cstring>

extern "C" int  nvs_stub_rule_count(void);
extern "C" void nvs_stub_refuse(bool refuse);
extern "C" void nvs_stub_op_ms(uint32_t ms);
extern "C" int  nvs_stub_ops(void);
extern "C" bool nvs_stub_in_op(void);
extern "C" void rule_store_foreach_dirty(void (*cb)(uint16_t, bool, const RuleSlot*, void*), void* ctx);

static int s_failures = 0;
#define CHECK(cond, msg) do {                                         \
    if (cond) { printf("PASS: %s\n", msg); }                          \
    else      { printf("FAIL: %s\n", msg); s_failures++; }            \
} while (0)

static RuleSlot rule(uint16_t id, const char* name) {
    RuleSlot s{};
    s.rule_id = id;
    s.enabled = 1;
    strncpy(s.name, name, sizeof(s.name) - 1);
    return s;
}
static int pending() {
    int n = 0;
    rule_store_foreach_dirty([](uint16_t, bool, const RuleSlot*, void* c) { ++*static_cast<int*>(c); }, &n);
    return n;
}
static int64_t s_took_ms;
static bool waited(uint16_t id) {
    const int64_t t0 = esp_timer_get_time();
    const bool ok = rule_store_wait_saved(id);
    s_took_ms = (esp_timer_get_time() - t0) / 1000;
    return ok;
}
static void until_in_op() { for (int i = 0; i < 2000 && !nvs_stub_in_op(); i++) vTaskDelay(1); }

int main() {
    RuleSlot out{};
    rule_store_init();

    // Without the flush task a mark writes at once and answers for itself.
    RuleSlot a = rule(1, "a");
    nvs_stub_refuse(true);
    CHECK(!rule_store_mark_dirty(&a), "no task, flash refuses: the mark itself says so");
    nvs_stub_refuse(false);
    CHECK(rule_store_mark_dirty(&a) && rule_store_wait_saved(1) && nvs_stub_rule_count() == 1, "no task: written at once");
    CHECK(rule_store_mark_delete(1) && rule_store_wait_saved(1) && nvs_stub_rule_count() == 0, "no task: deleted at once");
    CHECK(rule_store_mark_delete(1), "no task: deleting what is not there is no failure");

    rule_store_flush_init();

    // ── The first write after the start ──
    CHECK(rule_store_mark_dirty(&a) && waited(1), "the first rule after a start is saved");
    CHECK(nvs_stub_rule_count() == 1 && pending() == 0 && s_took_ms < 100, "it is in flash, and the wait was short");

    // ── Refused: told at once, kept, tried again once a minute ──
    nvs_stub_refuse(true);
    RuleSlot a2 = rule(1, "a2");
    rule_store_mark_dirty(&a2);
    CHECK(!waited(1) && s_took_ms < 100, "a refused write is told at once, not after the 2 s");
    CHECK(rule_store_load(1, &out) && !strcmp(out.name, "a2"), "readers keep the change");
    int ops = nvs_stub_ops();
    vTaskDelay(58000);
    CHECK(nvs_stub_ops() == ops, "no other try in the minute after it");
    vTaskDelay(4000);
    CHECK(nvs_stub_ops() == ops + 1, "one try after a minute");
    ops = nvs_stub_ops();
    RuleSlot a3 = rule(1, "a3");
    rule_store_mark_dirty(&a3);
    CHECK(!waited(1) && nvs_stub_ops() == ops + 1, "a new edit is tried at once, not after the minute");
    nvs_stub_refuse(false);
    vTaskDelay(62000);
    CHECK(pending() == 0 && rule_store_load(1, &out) && !strcmp(out.name, "a3"), "with room again the next try saves it");

    // ── Taken back after a refused write (simple_rules_add's rollback) ──
    nvs_stub_refuse(true);
    RuleSlot b = rule(2, "b");
    rule_store_mark_dirty(&b);
    CHECK(!waited(2), "a refused new rule");
    rule_store_mark_delete(2);
    vTaskDelay(1500);
    CHECK(!rule_store_load(2, &out) && pending() == 0 && nvs_stub_rule_count() == 1,
          "taken back: not readable, not pending, not in flash, flash still full");
    nvs_stub_refuse(false);

    // ── Flash that does not answer in 2 s ──
    nvs_stub_op_ms(3000);
    RuleSlot c = rule(3, "c");
    rule_store_mark_dirty(&c);
    CHECK(!waited(3) && s_took_ms >= 2000 && s_took_ms < 2200, "a write that takes 3 s: given up after 2");
    CHECK(nvs_stub_in_op(), "it is still in flight");
    rule_store_mark_delete(3);
    vTaskDelay(8000);
    CHECK(!rule_store_load(3, &out) && pending() == 0 && nvs_stub_rule_count() == 1,
          "taken back in flight: the late write is erased again");

    // ── Changed again while a write is in flight: the answer is about the newer one ──
    nvs_stub_op_ms(500);
    nvs_stub_refuse(true);
    RuleSlot d = rule(4, "d");
    rule_store_mark_dirty(&d);
    until_in_op();
    nvs_stub_refuse(false);
    RuleSlot d2 = rule(4, "d2");
    rule_store_mark_dirty(&d2);
    CHECK(waited(4), "the older write's failure is not the newer one's answer");
    CHECK(pending() == 0 && rule_store_load(4, &out) && !strcmp(out.name, "d2"), "the newer text is in flash");
    rule_store_mark_dirty(&d);
    until_in_op();
    nvs_stub_refuse(true);
    rule_store_mark_dirty(&d2);
    CHECK(!waited(4), "nor is the older write's success");
    nvs_stub_op_ms(0);

    // ── A refused delete ──
    rule_store_mark_delete(1);
    CHECK(!waited(1), "a refused delete is told");
    CHECK(!rule_store_load(1, &out) && nvs_stub_rule_count() == 2, "the rule is gone for readers, still in flash");
    nvs_stub_refuse(false);
    vTaskDelay(62000);
    CHECK(pending() == 0 && nvs_stub_rule_count() == 1, "erased at the next try");

    // ── flush_now (a restart) does not wait for the minute ──
    nvs_stub_refuse(true);
    rule_store_mark_dirty(&a);
    waited(1);
    nvs_stub_refuse(false);
    rule_store_flush_now();
    CHECK(pending() == 0 && nvs_stub_rule_count() == 2, "flush_now tries a refused write right away");

    printf("%s (%d failure%s)\n", s_failures ? "FAILED" : "OK", s_failures, s_failures == 1 ? "" : "s");
    return s_failures ? 1 : 0;
}
