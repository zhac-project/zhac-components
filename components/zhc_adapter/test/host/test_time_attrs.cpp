// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// time_attrs.hpp against herdsman's timeService (C9). Expected values: herdsman's recalculateTimeData /
// getTimeClusterAttributes worked through with the IANA zones (Python zoneinfo, independent of this code); the
// hub gets its zone as a POSIX TZ string, the same rules.
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

// herdsman Device.onZclData's genTime read answer (C9 fix round 1, M8): each attribute asked for from
// getTimeClusterAttributes in its type, an id genTime does not have UNSUPPORTED (0x86); readResponse 0x01 with the
// read's TSN, server to client, default response off (0x18). Clock unset: the hub's rule, all UNSUPPORTED.
static void read_response() {
    zhc::TimeAttrs t{};
    t.time = 0x11223344u; t.time_zone = 3600; t.dst_start = 0x10000000u; t.dst_end = 0x20000000u; t.dst_shift = 3600;
    t.local_time = 0x11224164u;
    const std::uint8_t rd[] = {0x00, 0x55, 0x00, 0x07, 0x00, 0x00, 0x00, 0x01, 0x00, 0x06, 0x00, 0x08, 0x00, 0x09,
                               0x00, 0x0A, 0x00};
    std::uint8_t out[96];
    std::size_t n = zhac_time::gen_time_read_rsp(rd, sizeof(rd), &t, out, sizeof(out));
    const std::uint8_t want[] = {0x18, 0x55, 0x01,
                                 0x07, 0x00, 0x00, 0x23, 0x64, 0x41, 0x22, 0x11,
                                 0x00, 0x00, 0x00, 0xE2, 0x44, 0x33, 0x22, 0x11,
                                 0x01, 0x00, 0x00, 0x18, 0x0D,
                                 0x06, 0x00, 0x00, 0x23, 0x54, 0x41, 0x22, 0x11,                 // time + zone
                                 0x08, 0x00, 0x00, 0xE2, 0x44, 0x33, 0x22, 0x11,
                                 0x09, 0x00, 0x00, 0xE2, 0xC4, 0x84, 0x23, 0x11,                 // time + 1 day
                                 0x0A, 0x00, 0x86};
    if (n != sizeof(want) || std::memcmp(out, want, n) != 0) { ++g_fail; std::printf("FAIL genTime read answer\n"); }
    n = zhac_time::gen_time_read_rsp(rd, 7, nullptr, out, sizeof(out));
    const std::uint8_t unset[] = {0x18, 0x55, 0x01, 0x07, 0x00, 0x86, 0x00, 0x00, 0x86};
    if (n != sizeof(unset) || std::memcmp(out, unset, n) != 0) { ++g_fail; std::printf("FAIL genTime clock unset\n"); }
    const std::uint8_t report[] = {0x18, 0x01, 0x0A, 0x00, 0x00, 0xE2, 0, 0, 0, 0};
    const std::uint8_t cmd[] = {0x01, 0x01, 0x00};
    if (zhac_time::gen_time_read_rsp(report, sizeof(report), &t, out, sizeof(out)) != 0 ||
        zhac_time::gen_time_read_rsp(cmd, sizeof(cmd), &t, out, sizeof(out)) != 0) {
        ++g_fail; std::printf("FAIL genTime: only a profile-wide Read is answered\n");
    }
}

int main() {
    read_response();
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
