// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// time_attrs.hpp against herdsman's timeService (C9). Expected values: herdsman's recalculateTimeData /
// getTimeClusterAttributes worked through with the IANA zones (Python zoneinfo, independent of this code); the
// hub gets its zone as a POSIX TZ string, the same rules.
#include <cstdio>
#include <cstdlib>
#include <ctime>

#include "time_attrs.hpp"

namespace {
int g_fail = 0;
struct Case {
    const char* tz; std::time_t now; std::uint32_t time; std::int32_t zone; std::uint32_t start, end;
    std::int32_t shift; std::uint32_t local; const char* what;
};
constexpr Case kCases[] = {
    {"CET-1CEST,M3.5.0,M10.5.0/3", 1782900000, 836215200u, 3600, 828061200u, 846205199u, 3600, 836222400u,
     "Berlin, summer"},
    {"CET-1CEST,M3.5.0,M10.5.0/3", 1796119200, 849434400u, 3600, 828061200u, 846205199u, 3600, 849438000u,
     "Berlin, winter"},
    {"AEST-10AEDT,M10.1.0,M4.1.0/3", 1768435200, 821750400u, 36000, 812908800u, 828633599u, 3600, 821790000u,
     "Sydney, January (DST from last year)"},
    {"AEST-10AEDT,M10.1.0,M4.1.0/3", 1782864000, 836179200u, 36000, 844358400u, 860083199u, 3600, 836215200u,
     "Sydney, July (DST into next year)"},
    {"AEST-10AEDT,M10.1.0,M4.1.0/3", 1793491200, 846806400u, 36000, 844358400u, 860083199u, 3600, 846846000u,
     "Sydney, November"},
    {"JST-9", 1782864000, 836179200u, 32400, 0xFFFFFFFFu, 0xFFFFFFFFu, 0, 836211600u, "Tokyo, no DST"},
};
}  // namespace

int main() {
    for (const Case& c : kCases) {
        setenv("TZ", c.tz, 1);
        tzset();
        const zhc::TimeAttrs a = zhac_time::time_attrs(c.now);
        const bool ok = a.time == c.time && a.time_zone == c.zone && a.dst_start == c.start && a.dst_end == c.end &&
                        a.dst_shift == c.shift && a.local_time == c.local;
        if (!ok) {
            ++g_fail;
            std::printf("FAIL %s: time %u zone %d start %u end %u shift %d local %u\n", c.what, a.time, a.time_zone,
                        a.dst_start, a.dst_end, a.dst_shift, a.local_time);
        }
    }
    std::printf("time_attrs: %d of %zu failed\n", g_fail, sizeof(kCases) / sizeof(kCases[0]));
    return g_fail ? 1 : 0;
}
