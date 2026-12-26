// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The rules' move from the 64 KB `nvs` to the 1 MB `zhac_data`: whole or not at all, whenever the power goes; not
// before the image is settled (an older one, which reads nvs, may still come back); at boot or while running; and
// rules an older firmware made on nvs after the move are taken in, not lost.
#include "rule_store.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <cstdio>
#include <cstring>
#include <string>

extern "C" void nvs_stub_reset(void);
extern "C" int  nvs_stub_rules_on(const char* part);
extern "C" bool nvs_stub_part_empty(const char* part);
extern "C" void nvs_stub_part_unusable(const char* part, bool on);
extern "C" void nvs_stub_set_schema(uint16_t v);
extern "C" bool nvs_stub_corrupt_first_rule(void);
extern "C" void nvs_stub_cut_after(int n);
extern "C" int  nvs_stub_writes(void);
extern "C" void nvs_stub_find_fails(bool on);

static constexpr const char* kNvs = "nvs";
static constexpr const char* kData = "zhac_data";

static int s_failures = 0;
#define CHECK(cond, msg) do {                                         \
    if (cond) { printf("PASS: %s\n", msg); }                          \
    else      { printf("FAIL: %s\n", msg); s_failures++; }            \
} while (0)

static RuleSlot slot(uint16_t id, const char* name) {
    RuleSlot s{};
    s.rule_id = id;
    s.enabled = 1;
    snprintf(s.name, sizeof(s.name), "%s", name);
    s.src_len = (uint16_t)snprintf(reinterpret_cast<char*>(s.src), sizeof(s.src), "ON Event#e%u DO log x ENDON", id);
    return s;
}
static bool save(uint16_t id, const char* name) { const RuleSlot s = slot(id, name); return rule_store_save(&s); }

// "1:one 2:two ", in id order.
static std::string rules() {
    static RuleSlot all[16];
    const uint16_t n = rule_store_load_all(all, 16);
    std::string out;
    for (unsigned id = 0; id < 0x100; id++)
        for (uint16_t i = 0; i < n; i++)
            if (all[i].rule_id == id) out += std::to_string(id) + ":" + all[i].name + " ";
    return out;
}
static const std::string kThree = "1:one 2:two 7:seven ";
static void old_hub() {   // three rules on nvs, as every firmware so far leaves them
    nvs_stub_cut_after(-1);
    nvs_stub_reset();
    rule_store_init();
    save(1, "one"); save(2, "two"); save(7, "seven");
}

static int s_added = 0;
static void on_added() { s_added++; }

int main() {
    // ── without the partition, or not settled: as before ──
    old_hub();
    rule_store_init(nullptr, true);
    CHECK(rules() == kThree && nvs_stub_rules_on(kNvs) == 3, "no large partition: the rules stay on nvs");
    rule_store_init(kData, false);
    CHECK(save(8, "eight") && rules() == kThree + "8:eight ", "not settled: read and saved");
    CHECK(nvs_stub_rules_on(kNvs) == 4 && nvs_stub_part_empty(kData), "... on nvs, where the older firmware looks");

    // ── the move at boot ──
    old_hub();
    rule_store_init(kData, true);
    CHECK(rules() == kThree && nvs_stub_rules_on(kData) == 3, "settled: the rules are on the large partition");
    CHECK(nvs_stub_part_empty(kNvs), "... and nvs has its room back");
    CHECK(save(9, "nine") && rule_store_max_id() == 9 && rule_store_count() == 4 && nvs_stub_part_empty(kNvs),
          "a new rule, the count and the highest id come from there");
    CHECK(rule_store_delete(9) && rules() == kThree, "a delete too");
    rule_store_init(kData, false);   // the next update, on trial
    CHECK(rules() == kThree && save(1, "uno") && nvs_stub_part_empty(kNvs), "moved once: a later trial boot stays there");

    // ── a hub without rules ──
    nvs_stub_reset();
    rule_store_init(kData, true);
    CHECK(rules().empty() && save(1, "one") && nvs_stub_rules_on(kData) == 1 && nvs_stub_part_empty(kNvs), "a new hub starts there");

    // ── a power cut after every single write ──
    old_hub();
    nvs_stub_cut_after(1000);
    rule_store_init(kData, true);
    const int writes = nvs_stub_writes();
    bool cut_ok = writes >= 8, during_ok = true;
    for (int n = 0; n < writes; n++) {
        old_hub();
        nvs_stub_cut_after(n);
        rule_store_init(kData, true);
        during_ok = during_ok && rules() == kThree;
        nvs_stub_cut_after(-1);
        rule_store_init(kData, false);   // the hub starts again, first on an image that may not move them
        during_ok = during_ok && rules() == kThree;
        rule_store_init(kData, true);
        if (rules() != kThree || !nvs_stub_part_empty(kNvs) || nvs_stub_rules_on(kData) != 3) {
            printf("  cut after %d writes: %s\n", n, rules().c_str());
            cut_ok = false;
        }
    }
    CHECK(during_ok, "cut anywhere: every boot in between lists the three rules");
    CHECK(cut_ok, "cut anywhere: the next settled boot finishes the move");

    // ── no memory to list the rules: not taken for a hub without any ──
    old_hub();
    nvs_stub_find_fails(true);
    rule_store_init(kData, true);
    nvs_stub_find_fails(false);
    CHECK(nvs_stub_rules_on(kNvs) == 3 && rules() == kThree, "the list cannot be read: nothing moves, nothing is erased");

    // ── a stored rule that cannot be read is no reason to stay ──
    old_hub();
    nvs_stub_corrupt_first_rule();
    rule_store_init(kData, true);
    CHECK(rules() == "2:two 7:seven " && nvs_stub_part_empty(kNvs), "a damaged rule is left behind, the others move");

    // ── a newer firmware's rules on nvs are not touched ──
    old_hub();
    nvs_stub_set_schema(99);
    rule_store_init(kData, true);
    CHECK(!save(3, "x") && nvs_stub_rules_on(kNvs) == 3 && nvs_stub_part_empty(kData), "a newer schema: not moved, not erased");

    // ── the large partition does not open ──
    old_hub();
    nvs_stub_part_unusable(kData, true);
    rule_store_init(kData, true);
    CHECK(rules() == kThree && save(8, "eight"), "before the move: the rules on nvs go on working");
    nvs_stub_part_unusable(kData, false);
    rule_store_init(kData, true);
    nvs_stub_part_unusable(kData, true);
    rule_store_init(kData, true);
    CHECK(!save(1, "new") && nvs_stub_part_empty(kNvs), "after it: the store is shut, no second one starts on nvs");
    nvs_stub_part_unusable(kData, false);
    rule_store_init(kData, true);
    CHECK(rules() == kThree + "8:eight ", "... and the rules are back when it opens again");

    // ── an older firmware was installed after the move and made rules on nvs ──
    old_hub();
    rule_store_init(kData, true);
    rule_store_init();                    // the older firmware: sees none
    CHECK(rules().empty() && save(1, "neu") && save(3, "three"), "an older firmware starts an empty list on nvs");
    rule_store_init(kData, false);        // the update back, on trial
    CHECK(rules() == kThree && nvs_stub_rules_on(kNvs) == 2, "on trial: its rules are left for it");
    rule_store_init(kData, true);
    CHECK(rules() == "1:one 2:two 3:neu 4:three 7:seven ", "settled: they join the others, a taken id becomes a free one");
    CHECK(nvs_stub_part_empty(kNvs), "... and nvs is empty again");
    rule_store_init(kData, true);
    CHECK(rules() == "1:one 2:two 3:neu 4:three 7:seven ", "once only");

    // The same, with the power cut after every single write of it.
    const std::string kJoined = "1:one 2:two 3:neu 4:three 7:seven ";
    const auto older_rules = [] {
        old_hub();
        rule_store_init(kData, true);
        rule_store_init();
        save(1, "neu"); save(3, "three");
    };
    older_rules();
    nvs_stub_cut_after(1000);
    rule_store_init(kData, true);
    const int join_writes = nvs_stub_writes();
    bool join_ok = join_writes >= 5;
    for (int n = 0; n < join_writes; n++) {
        older_rules();
        nvs_stub_cut_after(n);
        rule_store_init(kData, true);
        nvs_stub_cut_after(-1);
        rule_store_init(kData, true);
        if (rules() != kJoined || !nvs_stub_part_empty(kNvs)) {
            printf("  cut after %d writes: %s\n", n, rules().c_str());
            join_ok = false;
        }
    }
    CHECK(join_ok, "cut anywhere: each of them joins once");

    // ── while running: the flush task does it (last: the task stays) ──
    old_hub();
    rule_store_init(kData, false);
    rule_store_flush_init();
    const RuleSlot pending = slot(5, "five");
    rule_store_mark_dirty(&pending);
    rule_store_move(on_added);
    vTaskDelay(1500);
    CHECK(rules() == "1:one 2:two 5:five 7:seven " && nvs_stub_part_empty(kNvs) && nvs_stub_rules_on(kData) == 4,
          "a running hub moves them too, an edit in the queue included");
    rule_store_mark_delete(5);
    CHECK(rule_store_wait_saved(5) && nvs_stub_rules_on(kData) == 3 && rules() == kThree, "edits after it go to the new place");
    CHECK(s_added == 0, "the same rules in a new place: nothing to reload");
    rule_store_init();
    save(1, "neu");
    rule_store_init(kData, false);        // the update back; the image becomes settled while it runs
    const RuleSlot fresh = slot(3, "drei");
    rule_store_mark_dirty(&fresh);
    rule_store_move(on_added);
    vTaskDelay(1500);
    CHECK(rules() == "1:one 2:two 3:drei 4:neu 7:seven " && nvs_stub_part_empty(kNvs),
          "rules of an older firmware join on a running hub, clear of a rule not on flash yet");
    CHECK(s_added == 1, "... and the caller is told to load them");

    printf("%s (%d failure%s)\n", s_failures ? "FAILED" : "OK", s_failures, s_failures == 1 ? "" : "s");
    return s_failures ? 1 : 0;
}
