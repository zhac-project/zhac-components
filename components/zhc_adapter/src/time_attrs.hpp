// SPDX-FileCopyrightText: 2025-2026 Evgenij Cjura and project contributors
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The genTime attributes as herdsman's timeService computes them (getTimeClusterAttributes /
// recalculateTimeData), from the hub's clock and its TZ setting: what a definition's time reply sends
// (ctx.wall_clock; SWV-ZF2's genTime answer, the Salus iT600 sync). Pure: host-tested with POSIX TZ strings.
//
// herdsman scans the current UTC year (Feb 1 to the next Jan 1, local) for offset changes; exactly two make a
// regular DST: northern (the first one forward) -> timeZone = the standard offset, dstStart = the first change,
// dstEnd = one second before the second; southern -> the period that holds now, from last year's or into next
// year's changes. Anything else: timeZone = the offset now, dstStart = dstEnd = 0xFFFFFFFF, dstShift 0.
#pragma once

#include <cstdint>
#include <ctime>

#include "zhc/runtime/dispatch.hpp"   // zhc::TimeAttrs

namespace zhac_time {

constexpr std::int64_t kEpoch2000 = 946684800;   // 2000-01-01 00:00 UTC

// Local time minus UTC at `t`, seconds (newlib has no tm_gmtoff).
inline long utc_offset(std::time_t t) {
    std::tm l{}, g{};
    localtime_r(&t, &l);
    gmtime_r(&t, &g);
    long days = l.tm_yday - g.tm_yday;
    if (l.tm_year != g.tm_year) days = l.tm_year > g.tm_year ? 1 : -1;
    return ((days * 24 + l.tm_hour - g.tm_hour) * 60 + l.tm_min - g.tm_min) * 60 + (l.tm_sec - g.tm_sec);
}

// One tzScan entry: the first second of the new offset, the new offset, new minus old (seconds).
struct Change { std::time_t at; long offset; long change; };

// tzScan(new Date(year, 1), new Date(year, 12)): the changes from local Feb 1 to local Jan 1 of the next year.
// ponytail: sampled every 16 days, then bisected; two changes within 16 days would read as none (no zone does).
inline int year_changes(int year, Change (&out)[3]) {
    auto local_first = [year](int mon) {
        std::tm t{};
        t.tm_year = year - 1900; t.tm_mon = mon; t.tm_mday = 1; t.tm_isdst = -1;
        return std::mktime(&t);
    };
    const std::time_t to = local_first(12);
    int n = 0;
    std::time_t a = local_first(1);
    long prev = utc_offset(a);
    while (a < to && n < 3) {
        const std::time_t b = a + 16 * 86400 < to ? a + 16 * 86400 : to;
        const long ob = utc_offset(b);
        if (ob != prev) {
            std::time_t lo = a, hi = b;   // utc_offset(lo) == prev, utc_offset(hi) == ob
            while (hi - lo > 1) {
                const std::time_t m = lo + (hi - lo) / 2;
                (utc_offset(m) == prev ? lo : hi) = m;
            }
            out[n++] = {hi, ob, ob - prev};
            prev = ob;
        }
        a = b;
    }
    return n;
}

inline zhc::TimeAttrs time_attrs(std::time_t now) {
    auto zigbee = [](std::time_t t) -> std::uint32_t { return t > kEpoch2000 ? std::uint32_t(t - kEpoch2000) : 0; };
    std::tm g{};
    gmtime_r(&now, &g);
    const int year = g.tm_year + 1900;
    zhc::TimeAttrs a{};
    long zone = utc_offset(now);
    std::uint32_t start = 0xFFFFFFFF, end = 0xFFFFFFFF;
    long shift = 0;
    Change c[3], o[3];
    if (year_changes(year, c) == 2) {
        if (c[0].change > 0) {                                   // northern hemisphere
            zone = c[1].offset; start = zigbee(c[0].at); end = zigbee(c[1].at - 1); shift = c[0].change;
        } else if (now < c[0].at) {                              // southern, DST began last year
            if (year_changes(year - 1, o) == 2) {
                zone = c[0].offset; start = zigbee(o[1].at); end = zigbee(c[0].at - 1); shift = o[1].change;
            }
        } else if (year_changes(year + 1, o) == 2) {             // southern, DST ends next year
            zone = c[0].offset; start = zigbee(c[1].at); end = zigbee(o[0].at - 1); shift = c[1].change;
        }
    }
    a.time = zigbee(now);
    a.time_zone = static_cast<std::int32_t>(zone);
    a.dst_start = start;
    a.dst_end = end;
    a.dst_shift = static_cast<std::int32_t>(shift);
    const std::uint32_t standard = a.time + static_cast<std::uint32_t>(zone);
    a.local_time = a.time >= start && a.time <= end ? standard + static_cast<std::uint32_t>(shift) : standard;
    return a;
}

}  // namespace zhac_time
