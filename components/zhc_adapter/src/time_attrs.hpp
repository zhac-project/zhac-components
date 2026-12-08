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

#include <cstddef>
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

// herdsman Device.onZclData's answer to a device's genTime Read Attributes (the coordinator serves the Time
// cluster): each attribute asked for from getTimeClusterAttributes in its genTime type, an id genTime does not have
// as UNSUPPORTED_ATTRIBUTE; readResponse 0x01 with the read's TSN, server to client, default response off (0x18).
// `t` null = the hub clock is unset: every attribute UNSUPPORTED (the hub's rule; herdsman always has a clock).
// timeStatus 0b1101; lastSetTime = time; validUntilTime = time + 1 day (herdsman: one day after its last
// recalculation, which the hub does on every answer). Returns the answer's length, 0 when `zcl` is not a
// profile-wide Read Attributes (or `out` cannot hold its header).
inline std::size_t gen_time_read_rsp(const std::uint8_t* zcl, std::size_t len, const zhc::TimeAttrs* t,
                                     std::uint8_t* out, std::size_t cap) {
    if (!zcl || len < 3 || cap < 3 || (zcl[0] & 0x03) != 0x00) return 0;
    const std::size_t hdr = (zcl[0] & 0x04) ? 5 : 3;
    if (len < hdr || zcl[hdr - 1] != 0x00) return 0;                 // Read Attributes
    out[0] = 0x18; out[1] = zcl[hdr - 2]; out[2] = 0x01;
    std::size_t n = 3;
    for (std::size_t i = hdr; i + 1 < len && n + 8 <= cap; i += 2) {
        const unsigned attr = zcl[i] | (zcl[i + 1] << 8);
        std::uint8_t type = 0;
        std::uint32_t v = 0;
        if (t) {
            switch (attr) {
                case 0x0000: type = 0xE2; v = t->time; break;
                case 0x0001: type = 0x18; v = 0x0D; break;
                case 0x0002: type = 0x2B; v = static_cast<std::uint32_t>(t->time_zone); break;
                case 0x0003: type = 0x23; v = t->dst_start; break;
                case 0x0004: type = 0x23; v = t->dst_end; break;
                case 0x0005: type = 0x2B; v = static_cast<std::uint32_t>(t->dst_shift); break;
                case 0x0006: type = 0x23; v = t->time + static_cast<std::uint32_t>(t->time_zone); break;
                case 0x0007: type = 0x23; v = t->local_time; break;
                case 0x0008: type = 0xE2; v = t->time; break;
                case 0x0009: type = 0xE2; v = t->time + 86400u; break;
                default: break;
            }
        }
        out[n++] = zcl[i];
        out[n++] = zcl[i + 1];
        if (!type) { out[n++] = 0x86; continue; }                   // UNSUPPORTED_ATTRIBUTE
        out[n++] = 0x00;
        out[n++] = type;
        const int w = type == 0x18 ? 1 : 4;
        for (int k = 0; k < w; ++k) out[n++] = static_cast<std::uint8_t>(v >> (8 * k));
    }
    return n;
}

}  // namespace zhac_time
