// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// hub-rule-lines.txt (argv[1]): "accept <rule>" or "refuse <rule>", rule texts at the edges of the language. A save
// must give each line its verdict; programs that write rules for the hub are tested against a copy of the same file.
#include "simple_rules.h"
#include "event_bus.h"

#include <cstdio>
#include <fstream>
#include <string>

extern void stub_rule_store_reset(void);

int main(int argc, char** argv) {
    std::ifstream in(argc > 1 ? argv[1] : "");
    if (!in) { printf("FAIL: cannot read the rule lines\n"); return 1; }
    event_bus_init();
    stub_rule_store_reset();
    simple_rules_init();
    // A pin is a strip and a sound is known, so only the language decides.
    simple_rules_set_io_hooks([](SimpleRulesIoOp, const char*, char*, size_t) { return true; }, nullptr);
    simple_rules_set_sound_hooks([](const char*, bool, char*, size_t) { return true; }, nullptr);

    int lines = 0, wrong = 0;
    for (std::string line; std::getline(in, line); lines++) {
        const bool accept = line.rfind("accept ", 0) == 0;
        const bool known = accept || line.rfind("refuse ", 0) == 0;
        char err[192] = "";
        const bool ok = known && simple_rules_check(line.c_str() + 7, err, sizeof(err));
        if (known && ok == accept) continue;
        printf("FAIL: line %d: %s\n      the hub says: %s\n", lines + 1, line.c_str(), !known ? "no verdict" : ok ? "accept" : err);
        wrong++;
    }
    if (lines < 30) { printf("FAIL: only %d lines\n", lines); wrong++; }
    printf("%s: %d lines, %d wrong\n", wrong ? "FAILED" : "OK", lines, wrong);
    return wrong ? 1 : 0;
}
